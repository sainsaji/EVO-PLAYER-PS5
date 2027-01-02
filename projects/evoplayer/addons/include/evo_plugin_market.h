/*
 * evo_plugin_market - the plugin Marketplace (#400): the catalog (index.json
 * from the evo-plugins repository, or any server set in
 * <plugins>/.market.conf), and installing, updating and removing plugins.
 *
 * Installing is all-or-nothing: the zip's sha256 must match the catalog, it
 * is unpacked into <plugins>/.tmp-<id>/, its plugin.json must load and name
 * the same id and version, and only then does it replace <plugins>/<id>/ (a
 * failed swap puts the old folder back). The plugin's own settings.json is
 * kept across an update. Docs: docs/plugins/marketplace.md.
 */
#ifndef EVO_PLUGIN_MARKET_H
#define EVO_PLUGIN_MARKET_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EVO_MARKET_MAX 64
#define EVO_MARKET_DEFAULT_URL "https://raw.githubusercontent.com/sainsaji/evo-plugins/main/index.json"

typedef struct evo_market_entry {
    char   id[64];
    char   name[64];
    char   version[24];
    char   min_evo[24];
    int    api;
    char   kinds[96];            /* "subtitles, source" */
    char   author[64];
    char   description[256];
    char   permissions[192];     /* "network:api.x.com, settings" */
    char   icon[384];            /* URL */
    char   zip[384];             /* URL */
    char   sha256[65];
    long   size;
} evo_market_entry_t;

/* index.json -> entries (bad or incomplete entries are skipped). Returns how
 * many, or -1 when it is not a catalog at all. */
int  evo_market_parse_index(const char *json, evo_market_entry_t *out, int max);

/* The sha256 of a buffer, lowercase hex. */
void evo_market_sha256(const void *data, size_t n, char out[65]);

/* Unpacks a zip into dir (which must exist). Plain relative paths only; at
 * most 256 entries and 8 MB unpacked. 0, or -1 with err. */
int  evo_market_unzip(const unsigned char *zip, size_t len, const char *dir, char *err, size_t errcap);

/* Installs or updates entry e from its downloaded zip into root/<id>.
 * evo_version is for the manifest's min_evo check. 0, or -1 with err (and
 * nothing changed on disk). */
int  evo_market_install(const evo_market_entry_t *e, const unsigned char *zip, size_t len,
                        const char *root, const char *evo_version, char *err, size_t errcap);

/* Deletes root/<id>. 0, or -1. */
int  evo_market_remove(const char *root, const char *id);
/* #401: deletes root/<id>'s files but keeps settings.json and the folder
 * (removing the Marketplace copy of a built-in plugin). 0, or -1. */
int  evo_market_remove_code(const char *root, const char *id);

/* <0, 0, >0 like strcmp on two semver strings (a thin wrapper for the UI). */
int  evo_market_version_cmp(const char *a, const char *b);

#ifdef __cplusplus
}
#endif

#endif /* EVO_PLUGIN_MARKET_H */
