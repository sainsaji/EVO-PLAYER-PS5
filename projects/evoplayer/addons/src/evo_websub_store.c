/* The web subtitle download registry is also the authority for deletion. */
#include "evo_websub.h"
#include "evo_websub_store.h"
#include "evo_data_path.h"
#include "cJSON.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t s_db_mu = PTHREAD_MUTEX_INITIALIZER;

/* The whole file: a cut copy would not parse, and the next put would then
 * replace the record with a list of one. */
static cJSON *websub_db_read(const char *db_path)
{
    FILE *f = fopen(db_path, "rb");
    if (!f) return NULL;
    size_t cap = 16384, n = 0;
    char *buf = (char *)malloc(cap);
    while (buf) {
        n += fread(buf + n, 1, cap - 1 - n, f);
        if (n < cap - 1 || cap >= (4u << 20)) break;   /* EOF, or absurdly big */
        char *nb = (char *)realloc(buf, cap * 2);
        if (!nb) { free(buf); buf = NULL; break; }
        buf = nb;
        cap *= 2;
    }
    fclose(f);
    if (!buf) return NULL;
    buf[n] = 0;
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    return root;
}

/* Downloads that could not go next to the movie all land in one shared
 * file, websub_pick.srt, overwritten by the next one. It is no saved copy of
 * any of them, so it is never recorded, and old records of it are ignored. */
static int websub_is_shared_pick(const char *path)
{
    const char *slash = path ? strrchr(path, '/') : NULL;
    return path && strcmp(slash ? slash + 1 : path, "websub_pick.srt") == 0;
}

static int websub_db_write(const char *db_path, cJSON *root)
{
    char tmp[516];
    int len = snprintf(tmp, sizeof tmp, "%s.tmp", db_path);
    if (len < 0 || (size_t)len >= sizeof tmp) return 0;
    char *s = cJSON_PrintUnformatted(root);
    if (!s) return 0;

    int ok = 0;
    FILE *f = fopen(tmp, "wb");
    if (f) {
        int wrote = fputs(s, f) != EOF;
        int closed = fclose(f) == 0;
        ok = wrote && closed && rename(tmp, db_path) == 0;
        if (!ok) unlink(tmp);
    }
    free(s);
    return ok;
}

/* key = "<site>|<url>" -> saved path */
int evo_websub_db_get(const char *key, char *out, int cap)
{
    out[0] = 0;
    cJSON *root = websub_db_read(evo_data_path("websub_downloads.json"));
    if (!root) return 0;
    const cJSON *dl = cJSON_GetObjectItemCaseSensitive(root, "downloads");
    const cJSON *e = dl ? cJSON_GetObjectItemCaseSensitive(dl, key) : NULL;
    int ok = e && cJSON_IsString(e) && e->valuestring && e->valuestring[0] &&
             !websub_is_shared_pick(e->valuestring);
    if (ok) snprintf(out, (size_t)cap, "%s", e->valuestring);
    cJSON_Delete(root);
    return ok;
}

void evo_websub_db_put(const char *key, const char *path)
{
    if (!key || !path || websub_is_shared_pick(path)) return;
    pthread_mutex_lock(&s_db_mu);
    const char *db_path = evo_data_path("websub_downloads.json");
    cJSON *root = websub_db_read(db_path);
    if (!root) root = cJSON_CreateObject();
    if (!root) {
        pthread_mutex_unlock(&s_db_mu);
        return;
    }
    cJSON *dl = cJSON_GetObjectItemCaseSensitive(root, "downloads");
    if (!cJSON_IsObject(dl)) {
        dl = cJSON_CreateObject();
        cJSON_AddItemToObject(root, "downloads", dl);
    }
    cJSON_DeleteItemFromObject(dl, key);
    cJSON_AddStringToObject(dl, key, path);
    /* the db is a convenience cache, not an archive: cap at 200 entries */
    while (cJSON_GetArraySize(dl) > 200) {
        cJSON *first = cJSON_GetArrayItem(dl, 0);
        if (!first) break;
        cJSON_DeleteItemFromObject(dl, first->string ? first->string : "");
    }
    websub_db_write(db_path, root);
    cJSON_Delete(root);
    pthread_mutex_unlock(&s_db_mu);
}

static int websub_db_matches(const cJSON *entry, const char *path)
{
    return cJSON_IsString(entry) && entry->valuestring && strcmp(entry->valuestring, path) == 0;
}

static int websub_db_contains(const cJSON *downloads, const char *path)
{
    if (!cJSON_IsObject(downloads)) return 0;
    const cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, downloads) {
        if (websub_db_matches(entry, path)) return 1;
    }
    return 0;
}

int evo_websub_is_our_file(const char *path)
{
    if (!path || !path[0]) return 0;
    cJSON *root = websub_db_read(evo_data_path("websub_downloads.json"));
    const int found = websub_db_contains(cJSON_GetObjectItemCaseSensitive(root, "downloads"), path);
    cJSON_Delete(root);
    return found;
}

int evo_websub_db_delete(const char *path)
{
    if (!path || !path[0]) return 0;
    pthread_mutex_lock(&s_db_mu);
    const char *db_path = evo_data_path("websub_downloads.json");
    cJSON *root = websub_db_read(db_path);
    cJSON *dl = cJSON_GetObjectItemCaseSensitive(root, "downloads");
    int result = 0;
    if (websub_db_contains(dl, path)) {
        result = -1;
        cJSON *original = websub_db_read(db_path);
        if (original) {
            /* The vendored cJSON indexes object children as well as arrays. */
            for (int i = cJSON_GetArraySize(dl) - 1; i >= 0; --i) {
                if (websub_db_matches(cJSON_GetArrayItem(dl, i), path))
                    cJSON_DeleteItemFromArray(dl, i);
            }
            /* Revoke ownership before unlinking, so reusing the filename
             * cannot make a replacement file eligible for deletion. */
            if (websub_db_write(db_path, root)) {
                if (unlink(path) == 0)
                    result = 1;
                else if (errno != ENOENT)
                    websub_db_write(db_path, original);
            }
            cJSON_Delete(original);
        }
    }
    cJSON_Delete(root);
    pthread_mutex_unlock(&s_db_mu);
    return result;
}
