/*
 * evo_plugin_manifest - plugin.json, semver and the network permission (#397).
 * Pure C + cJSON, no I/O: the host tests drive it directly.
 */
#include "evo_plugin.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static void set_err(char *err, size_t cap, const char *msg, const char *arg)
{
    if (!err || !cap) return;
    if (arg) snprintf(err, cap, "%s%s", msg, arg);
    else snprintf(err, cap, "%s", msg);
}

static int copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) return -1;
    memcpy(dst, src, n + 1);
    return 0;
}

int evo_semver_parse(const char *s, int v[3])
{
    if (!s || !*s) return -1;
    const char *p = s;
    for (int i = 0; i < 3; ++i) {
        if (!isdigit((unsigned char)*p)) return -1;
        /* no leading zeros ("01"), as semver says */
        if (*p == '0' && isdigit((unsigned char)p[1])) return -1;
        long n = 0;
        while (isdigit((unsigned char)*p)) {
            n = n * 10 + (*p - '0');
            if (n > 99999) return -1;
            ++p;
        }
        v[i] = (int)n;
        if (i < 2) {
            if (*p != '.') return -1;
            ++p;
        }
    }
    if (*p == 0) return 0;
    if (*p != '-' && *p != '+') return -1;
    ++p;
    if (!*p) return -1;
    for (; *p; ++p)
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-' && *p != '+') return -1;
    return 0;
}

int evo_semver_cmp(const char *a, const char *b)
{
    int va[3], vb[3];
    const int ra = evo_semver_parse(a, va), rb = evo_semver_parse(b, vb);
    if (ra || rb) return (ra ? -1 : 0) - (rb ? -1 : 0);
    for (int i = 0; i < 3; ++i)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    /* a pre-release sorts before its release: 1.0.0-beta < 1.0.0 */
    const int pa = strchr(a, '-') != NULL, pb = strchr(b, '-') != NULL;
    return pb - pa;
}

/* org.evo.hello: at least two dot-separated labels of [a-z0-9_-], the first
 * starting with a letter. Used as a folder name, so nothing else is allowed. */
static int valid_id(const char *id)
{
    size_t n = strlen(id);
    if (n < 3 || n >= EVO_PLUGIN_ID_MAX) return 0;
    if (!islower((unsigned char)id[0])) return 0;
    int dots = 0;
    char prev = 0;
    for (const char *p = id; *p; ++p) {
        const char c = *p;
        if (c == '.') {
            if (prev == '.' || prev == 0) return 0;
            ++dots;
        } else if (!(islower((unsigned char)c) || isdigit((unsigned char)c) || c == '_' || c == '-')) {
            return 0;
        }
        prev = c;
    }
    return dots >= 1 && prev != '.';
}

static int valid_host_pattern(const char *h)
{
    if (strcmp(h, "*") == 0) return 1;
    const char *p = h;
    if (p[0] == '*' && p[1] == '.') p += 2;
    if (!*p) return 0;
    for (; *p; ++p)
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '-')) return 0;
    return 1;
}

static const char *get_string(const cJSON *root, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(it) && it->valuestring ? it->valuestring : NULL;
}

int evo_plugin_manifest_parse(const char *json, const char *evo_version,
                              evo_plugin_manifest_t *m, char *err, size_t errcap)
{
    if (!json || !m) {
        set_err(err, errcap, "no manifest", NULL);
        return -1;
    }
    memset(m, 0, sizeof *m);
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        set_err(err, errcap, "plugin.json is not a JSON object", NULL);
        return -1;
    }
    int rc = -1;
    const char *s;

    static const char *const required[] = {"id", "name", "version"};
    for (size_t i = 0; i < sizeof required / sizeof required[0]; ++i) {
        if (!get_string(root, required[i]) || !*get_string(root, required[i])) {
            set_err(err, errcap, "missing field: ", required[i]);
            goto out;
        }
    }

    s = get_string(root, "id");
    if (!valid_id(s)) { set_err(err, errcap, "bad id (want reverse-dns like org.evo.hello): ", s); goto out; }
    copy_str(m->id, sizeof m->id, s);

    if (copy_str(m->name, sizeof m->name, get_string(root, "name"))) {
        set_err(err, errcap, "name is too long", NULL);
        goto out;
    }

    s = get_string(root, "version");
    int v[3];
    if (evo_semver_parse(s, v) || copy_str(m->version, sizeof m->version, s)) {
        set_err(err, errcap, "bad version (want semver like 1.0.0): ", s);
        goto out;
    }

    const cJSON *api = cJSON_GetObjectItemCaseSensitive(root, "api");
    if (!api) { set_err(err, errcap, "missing field: ", "api"); goto out; }
    if (!cJSON_IsNumber(api) || api->valuedouble < 1 || api->valuedouble != (int)api->valuedouble) {
        set_err(err, errcap, "bad api (want a whole number >= 1)", NULL);
        goto out;
    }
    m->api = (int)api->valuedouble;
    if (m->api > EVO_PLUGIN_API_VERSION) {
        set_err(err, errcap, "needs a newer EVO (plugin API too new)", NULL);
        goto out;
    }

    if ((s = get_string(root, "author")) && copy_str(m->author, sizeof m->author, s)) {
        set_err(err, errcap, "author is too long", NULL);
        goto out;
    }
    if ((s = get_string(root, "description")) && copy_str(m->description, sizeof m->description, s)) {
        set_err(err, errcap, "description is too long", NULL);
        goto out;
    }

    if ((s = get_string(root, "min_evo")) && *s) {
        if (evo_semver_parse(s, v) || copy_str(m->min_evo, sizeof m->min_evo, s)) {
            set_err(err, errcap, "bad min_evo: ", s);
            goto out;
        }
        if (evo_version && evo_semver_cmp(evo_version, s) < 0) {
            set_err(err, errcap, "needs EVO ", s);
            goto out;
        }
    }

    const cJSON *kinds = cJSON_GetObjectItemCaseSensitive(root, "kinds");
    if (kinds) {
        if (!cJSON_IsArray(kinds)) { set_err(err, errcap, "kinds must be a list", NULL); goto out; }
        const cJSON *k;
        cJSON_ArrayForEach(k, kinds) {
            if (!cJSON_IsString(k) || !*k->valuestring) { set_err(err, errcap, "kinds must be strings", NULL); goto out; }
            if (m->kind_count >= EVO_PLUGIN_KINDS_MAX) { set_err(err, errcap, "too many kinds", NULL); goto out; }
            if (copy_str(m->kinds[m->kind_count], sizeof m->kinds[0], k->valuestring)) {
                set_err(err, errcap, "kind name too long: ", k->valuestring);
                goto out;
            }
            ++m->kind_count;
        }
    }

    const cJSON *perms = cJSON_GetObjectItemCaseSensitive(root, "permissions");
    if (perms) {
        if (!cJSON_IsArray(perms)) { set_err(err, errcap, "permissions must be a list", NULL); goto out; }
        const cJSON *p;
        cJSON_ArrayForEach(p, perms) {
            if (!cJSON_IsString(p)) { set_err(err, errcap, "permissions must be strings", NULL); goto out; }
            const char *ps = p->valuestring;
            if (strcmp(ps, "settings") == 0) {
                m->perm_settings = 1;
            } else if (strcmp(ps, "playback") == 0) {
                m->perm_playback = 1;
            } else if (strncmp(ps, "network:", 8) == 0) {
                char host[96];
                if (copy_str(host, sizeof host, ps + 8)) { set_err(err, errcap, "host too long: ", ps + 8); goto out; }
                for (char *c = host; *c; ++c) *c = (char)tolower((unsigned char)*c);
                if (!valid_host_pattern(host)) { set_err(err, errcap, "bad network host: ", ps + 8); goto out; }
                if (m->net_host_count >= EVO_PLUGIN_HOSTS_MAX) { set_err(err, errcap, "too many network hosts", NULL); goto out; }
                memcpy(m->net_hosts[m->net_host_count++], host, strlen(host) + 1);
            } else {
                set_err(err, errcap, "unknown permission: ", ps);
                goto out;
            }
        }
    }
    rc = 0;
out:
    cJSON_Delete(root);
    return rc;
}

/* Lower-cased host of an http(s) URL; 0 on success. */
static int url_host(const char *url, char *host, size_t cap)
{
    const char *p;
    if (strncmp(url, "https://", 8) == 0) p = url + 8;
    else if (strncmp(url, "http://", 7) == 0) p = url + 7;
    else return -1;
    size_t n = strcspn(p, "/?#");
    /* "allowed.com@evil.com" would fool a naive check: no userinfo at all */
    if (memchr(p, '@', n)) return -1;
    const char *colon = memchr(p, ':', n);
    if (colon) n = (size_t)(colon - p);
    if (n == 0 || n >= cap) return -1;
    for (size_t i = 0; i < n; ++i) host[i] = (char)tolower((unsigned char)p[i]);
    host[n] = 0;
    return 0;
}

int evo_plugin_url_allowed(const evo_plugin_manifest_t *m, const char *url)
{
    char host[256];
    if (!m || !url || url_host(url, host, sizeof host)) return 0;
    const size_t hl = strlen(host);
    for (int i = 0; i < m->net_host_count; ++i) {
        const char *pat = m->net_hosts[i];
        if (strcmp(pat, "*") == 0) return 1;
        if (pat[0] == '*' && pat[1] == '.') {
            const char *base = pat + 2;
            const size_t bl = strlen(base);
            if (strcmp(host, base) == 0) return 1;
            if (hl > bl + 1 && strcmp(host + hl - bl, base) == 0 && host[hl - bl - 1] == '.') return 1;
        } else if (strcmp(host, pat) == 0) {
            return 1;
        }
    }
    return 0;
}
