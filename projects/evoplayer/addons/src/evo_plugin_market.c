/*
 * evo_plugin_market - catalog parsing, zip unpacking and the all-or-nothing
 * install / update / remove of Marketplace plugins (#400). See
 * evo_plugin_market.h. Thread: any (the UI runs it on a worker); no network
 * here - the caller downloads.
 */
#include "evo_plugin_market.h"
#include "evo_plugin.h"
#include "evo_readdir.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "cJSON.h"

#define ZIP_MAX_ENTRIES 256
#define ZIP_MAX_TOTAL   (8u * 1024u * 1024u)

/* ---- catalog ------------------------------------------------------------- */

static void str_of(char *dst, size_t cap, const cJSON *o, const char *name)
{
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, name));
    snprintf(dst, cap, "%s", v ? v : "");
}

static void join_list(char *dst, size_t cap, const cJSON *o, const char *name)
{
    dst[0] = 0;
    size_t used = 0;
    const cJSON *it;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(o, name);
    if (!cJSON_IsArray(arr)) return;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsString(it) || !it->valuestring) continue;
        const int w = snprintf(dst + used, cap - used, "%s%s", used ? ", " : "", it->valuestring);
        if (w < 0 || (size_t)w >= cap - used) break;
        used += (size_t)w;
    }
}

static int is_hex64(const char *s)
{
    if (strlen(s) != 64) return 0;
    for (; *s; ++s)
        if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) return 0;
    return 1;
}

int evo_market_parse_index(const char *json, evo_market_entry_t *out, int max)
{
    if (!json || !out || max <= 0) return -1;
    cJSON *root = cJSON_Parse(json);
    const cJSON *list = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "plugins") : NULL;
    if (!cJSON_IsArray(list)) {
        cJSON_Delete(root);
        return -1;
    }
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, list) {
        if (n >= max) break;
        if (!cJSON_IsObject(it)) continue;
        evo_market_entry_t *e = &out[n];
        memset(e, 0, sizeof *e);
        str_of(e->id, sizeof e->id, it, "id");
        str_of(e->name, sizeof e->name, it, "name");
        str_of(e->version, sizeof e->version, it, "version");
        str_of(e->min_evo, sizeof e->min_evo, it, "min_evo");
        str_of(e->author, sizeof e->author, it, "author");
        str_of(e->description, sizeof e->description, it, "description");
        str_of(e->icon, sizeof e->icon, it, "icon");
        str_of(e->zip, sizeof e->zip, it, "zip");
        str_of(e->sha256, sizeof e->sha256, it, "sha256");
        join_list(e->kinds, sizeof e->kinds, it, "kinds");
        join_list(e->permissions, sizeof e->permissions, it, "permissions");
        const cJSON *api = cJSON_GetObjectItemCaseSensitive(it, "api");
        e->api = cJSON_IsNumber(api) ? (int)api->valuedouble : 0;
        const cJSON *size = cJSON_GetObjectItemCaseSensitive(it, "size");
        e->size = cJSON_IsNumber(size) ? (long)size->valuedouble : 0;
        int v[3];
        /* an entry EVO could not install is left out, not shown broken */
        if (!e->id[0] || !e->name[0] || evo_semver_parse(e->version, v) != 0 || e->api < 1 ||
            (strncmp(e->zip, "https://", 8) != 0 && strncmp(e->zip, "http://", 7) != 0) ||
            !is_hex64(e->sha256))
            continue;
        ++n;
    }
    cJSON_Delete(root);
    return n;
}

int evo_market_version_cmp(const char *a, const char *b)
{
    return evo_semver_cmp(a, b);
}

/* ---- files ----------------------------------------------------------------- */

/* Deletes a folder and what is in it (two levels of subfolders at most,
 * which is all a plugin may have). */
static int remove_tree(const char *dir, int depth)
{
    struct stat st;
    if (stat(dir, &st) != 0) return 0;                     /* gone already */
    if (!S_ISDIR(st.st_mode)) return unlink(dir) == 0 ? 0 : -1;
    evo_dir_t *d = evo_opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    char path[512];
    int bad = 0;
    while ((e = evo_readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (unlink(path) != 0) {
            if (depth > 0 && remove_tree(path, depth - 1) == 0) continue;
            bad = 1;
        }
    }
    evo_closedir(d);
    return (rmdir(dir) == 0 && !bad) ? 0 : -1;
}

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int write_file(const char *path, const unsigned char *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    const int ok = n == 0 || fwrite(data, 1, n, f) == n;
    return (fclose(f) == 0 && ok) ? 0 : -1;
}

/* ---- zip --------------------------------------------------------------------- */

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* A relative path of letters, digits and . _ - with / between parts; no
 * empty part, no "." or ".." part, no leading /. */
static int safe_name(const char *s)
{
    if (!s[0] || s[0] == '/') return 0;
    const char *part = s;
    for (const char *p = s;; ++p) {
        if (*p == '/' || *p == 0) {
            const size_t n = (size_t)(p - part);
            if (n == 0 && *p == '/') return 0;
            if ((n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.')) return 0;
            if (*p == 0) return 1;
            part = p + 1;
            continue;
        }
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-' || c == ' '))
            return 0;
    }
}

#define FAIL(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); return -1; } while (0)

int evo_market_unzip(const unsigned char *zip, size_t len, const char *dir, char *err, size_t errcap)
{
    if (!zip || len < 22 || !dir) FAIL("not a zip");
    /* end of central directory: the last 22+ bytes, a comment may follow */
    size_t eocd = (size_t)-1;
    const size_t lo = len > 22 + 65535 ? len - 22 - 65535 : 0;
    for (size_t i = len - 22 + 1; i-- > lo;)
        if (rd32(zip + i) == 0x06054b50u) { eocd = i; break; }
    if (eocd == (size_t)-1) FAIL("not a zip");
    const unsigned count = rd16(zip + eocd + 10);
    const uint32_t cd_size = rd32(zip + eocd + 12), cd_off = rd32(zip + eocd + 16);
    if (count > ZIP_MAX_ENTRIES) FAIL("too many files in the zip");
    if ((size_t)cd_off + cd_size > eocd) FAIL("damaged zip");

    size_t total = 0, p = cd_off;
    for (unsigned k = 0; k < count; ++k) {
        if (p + 46 > eocd || rd32(zip + p) != 0x02014b50u) FAIL("damaged zip");
        const unsigned method = rd16(zip + p + 10);
        const uint32_t crc = rd32(zip + p + 16);
        const uint32_t csize = rd32(zip + p + 20), usize = rd32(zip + p + 24);
        const unsigned nlen = rd16(zip + p + 28), xlen = rd16(zip + p + 30), clen = rd16(zip + p + 32);
        const uint32_t loff = rd32(zip + p + 42);
        if (p + 46 + nlen > eocd || nlen == 0 || nlen >= 200) FAIL("damaged zip");
        char name[200];
        memcpy(name, zip + p + 46, nlen);
        name[nlen] = 0;
        p += 46 + (size_t)nlen + xlen + clen;

        const int is_dir = name[nlen - 1] == '/';
        if (is_dir) name[nlen - 1] = 0;
        if (!safe_name(name)) FAIL("unsafe file name in the zip: %.60s", name);
        char out[512];
        snprintf(out, sizeof out, "%s/%s", dir, name);
        if (is_dir) {
            if (!exists(out) && mkdir(out, 0777) != 0) FAIL("cannot create %s", name);
            continue;
        }
        /* a file inside a folder the zip did not list first */
        for (char *s = out + strlen(dir) + 1; (s = strchr(s, '/')) != NULL; ++s) {
            *s = 0;
            if (!exists(out) && mkdir(out, 0777) != 0) FAIL("cannot create a folder for %s", name);
            *s = '/';
        }
        total += usize;
        if (total > ZIP_MAX_TOTAL) FAIL("the zip unpacks to more than 8 MB");

        if ((size_t)loff + 30 > len || rd32(zip + loff) != 0x04034b50u) FAIL("damaged zip");
        const size_t data = (size_t)loff + 30 + rd16(zip + loff + 26) + rd16(zip + loff + 28);
        if (data + csize > len) FAIL("damaged zip");
        unsigned char *buf = (unsigned char *)malloc(usize ? usize : 1);
        if (!buf) FAIL("out of memory");
        int ok = 0;
        if (method == 0 && csize == usize) {
            memcpy(buf, zip + data, usize);
            ok = 1;
        } else if (method == 8) {
            z_stream zs;
            memset(&zs, 0, sizeof zs);
            if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
                zs.next_in = (Bytef *)(zip + data);
                zs.avail_in = csize;
                zs.next_out = buf;
                zs.avail_out = usize;
                const int rc = inflate(&zs, Z_FINISH);
                ok = rc == Z_STREAM_END && zs.total_out == usize;
                inflateEnd(&zs);
            }
        }
        if (ok && (uint32_t)crc32(0L, buf, usize) != crc) ok = 0;
        if (ok) ok = write_file(out, buf, usize) == 0;
        free(buf);
        if (!ok) FAIL("could not unpack %s", name);
    }
    return 0;
}

/* ---- install / remove ---------------------------------------------------- */

int evo_market_install(const evo_market_entry_t *e, const unsigned char *zip, size_t len,
                       const char *root, const char *evo_version, char *err, size_t errcap)
{
    if (!e || !root) FAIL("nothing to install");
    char sum[65];
    evo_market_sha256(zip, len, sum);
    if (strcmp(sum, e->sha256) != 0) FAIL("the download is damaged (checksum does not match)");

    char tmp[320], dst[320], old[320], path[400];
    snprintf(tmp, sizeof tmp, "%s/.tmp-%s", root, e->id);
    snprintf(dst, sizeof dst, "%s/%s", root, e->id);
    snprintf(old, sizeof old, "%s/.old-%s", root, e->id);
    if (!exists(root)) mkdir(root, 0777);
    remove_tree(tmp, 2);
    if (mkdir(tmp, 0777) != 0) FAIL("cannot write to the plugins folder");

    char why[160] = {0};
    if (evo_market_unzip(zip, len, tmp, why, sizeof why) != 0) {
        remove_tree(tmp, 2);
        FAIL("%s", why);
    }
    /* the manifest must load here as it will at start-up, and be what the catalog said */
    snprintf(path, sizeof path, "%s/plugin.json", tmp);
    FILE *f = fopen(path, "rb");
    char *json = NULL;
    if (f) {
        json = (char *)calloc(1, 64 * 1024 + 1);
        if (json) fread(json, 1, 64 * 1024, f);
        fclose(f);
    }
    evo_plugin_manifest_t m;
    const int rc = json ? evo_plugin_manifest_parse(json, evo_version ? evo_version : "0.0.0", &m, why, sizeof why) : -1;
    free(json);
    if (rc != 0 || strcmp(m.id, e->id) != 0 || strcmp(m.version, e->version) != 0) {
        remove_tree(tmp, 2);
        if (rc != 0) FAIL("plugin.json: %s", why[0] ? why : "missing");
        FAIL("the zip holds a different plugin or version than the catalog says");
    }

    /* keep what the plugin stored (evo.settings) across an update */
    char keep_from[400];
    snprintf(keep_from, sizeof keep_from, "%s/settings.json", dst);
    snprintf(path, sizeof path, "%s/settings.json", tmp);
    if (exists(keep_from) && !exists(path)) rename(keep_from, path);

    remove_tree(old, 2);
    const int had_old = exists(dst);
    if (had_old && rename(dst, old) != 0) {
        remove_tree(tmp, 2);
        FAIL("cannot replace the installed version");
    }
    if (rename(tmp, dst) != 0) {
        if (had_old) rename(old, dst);                /* put it back */
        remove_tree(tmp, 2);
        FAIL("cannot move the plugin into place");
    }
    if (had_old) remove_tree(old, 2);
    return 0;
}

int evo_market_remove(const char *root, const char *id)
{
    if (!root || !id || !id[0] || strchr(id, '/') || id[0] == '.') return -1;
    char dir[320];
    snprintf(dir, sizeof dir, "%s/%s", root, id);
    if (!exists(dir)) return 0;
    return remove_tree(dir, 2);
}

/* #401: removing the Marketplace copy of a built-in keeps its settings.json
 * (the built-in copy reads the same file). */
int evo_market_remove_code(const char *root, const char *id)
{
    if (!root || !id || !id[0] || strchr(id, '/') || id[0] == '.') return -1;
    char dir[320], path[512];
    snprintf(dir, sizeof dir, "%s/%s", root, id);
    evo_dir_t *d = evo_opendir(dir);
    if (!d) return exists(dir) ? -1 : 0;
    struct dirent *e;
    int bad = 0;
    while ((e = evo_readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (strcmp(e->d_name, "settings.json") == 0) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (remove_tree(path, 2) != 0) bad = 1;
    }
    evo_closedir(d);
    return bad ? -1 : 0;
}
