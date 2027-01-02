/*
 * evo_provider_bundle.h - a provider's cache directory and its remote artwork.
 *
 * Each provider gets /data/evoplayer/providers/<id>/. The artwork registry
 * (ui_kit/src/evo_provider_art.cpp) keeps downloaded posters there, and every
 * path into it goes through evo_bundle_path(), which refuses anything that
 * could leave the directory.
 *
 * (The name is historical: providers used to download their own UI bundles
 * into this directory. That path is gone; EVO draws every provider screen.)
 */
#ifndef EVO_PROVIDER_BUNDLE_H
#define EVO_PROVIDER_BUNDLE_H

#include <stddef.h>
#include <stdint.h>

#include "evo_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EVO_BUNDLE_MAX_PATH          128          /* a path inside the directory */
#define EVO_BUNDLE_MAX_TEXTURE_BYTES (128u << 20) /* 128 MiB of decoded art       */

/* ------------------------------------------------------------------------- */
/* Paths                                                                     */
/* ------------------------------------------------------------------------- */

/*
 * The cache directory for `provider_id`, with no trailing slash:
 * "/data/evoplayer/providers/iptv". Returns NULL if the id is not valid.
 * The buffer is per-thread static - use it immediately.
 */
const char *evo_bundle_dir(const char *provider_id);

/*
 * Join `rel` onto that directory, refusing anything that could escape it.
 *
 * Rejects: a leading '/', a leading drive letter, any "..", any backslash, any
 * "scheme:" prefix, an empty component, a component that is just dots, and
 * anything longer than EVO_BUNDLE_MAX_PATH. Returns 0 on success.
 */
int evo_bundle_path(const char *provider_id, const char *rel,
                    char *out, size_t out_sz);

/* 1 when `rel` passes the same rules, without building a path. */
int evo_bundle_path_safe(const char *rel);

/*
 * mkdir -p over the directory part of a path from evo_bundle_path(). Returns 0
 * when the directory exists afterwards.
 *
 * Anything writing into a provider's cache has to call this first: nothing else
 * creates the intermediate levels, so the data root, "providers", the provider's
 * own directory and any subdirectory below it may all be absent.
 */
int evo_bundle_ensure_parent_dirs(const char *path);

/* ------------------------------------------------------------------------- */
/* Remote artwork                                                            */
/* ------------------------------------------------------------------------- */
/*
 * Poster walls are fetched per item: unbounded in count, and they must not
 * block a row from appearing. A request returns the key the picture will be
 * registered under; the provider host draws a letter tile until it is ready.
 *
 * The registry is an LRU under a byte cap; evicting a texture that is still on
 * screen just makes it draw the letter tile again, which is why the cap is
 * generous.
 *
 * Ask for `url`'s artwork and receive its key. The key is stable for a given
 * URL, so a caller can ask once, keep the key, and poll
 * evo_provider_art_ready() - it does not have to hold the URL or re-request.
 *
 *   1  the texture is registered and drawable now
 *   0  queued; the key becomes drawable after a later evo_provider_art_poll()
 *  -1  the URL is unusable - do not ask for it again
 *  -2  the in-flight queue is full; nothing was started. Keep the URL and ask
 *      again on a later tick, and stop asking for other rows this tick.
 */
int  evo_provider_art_request(const char *provider_id, const char *url,
                              char *out_key, size_t out_sz);

/* When a fetch of `url` fails, fetch `alt` instead, once, under the same key. The
 * card keeps its slot; only the letter tile is left when both fail. */
void evo_provider_art_set_fallback(const char *url, const char *alt);

/* 1 when `key` is registered and drawable. */
int  evo_provider_art_ready(const char *key);

/* Complete arrived downloads: decode, register, evict under the byte cap.
 * Called once per frame from the provider host's Tick(). */
void evo_provider_art_poll(void);

void evo_provider_art_set_budget(size_t bytes);
void evo_provider_art_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_PROVIDER_BUNDLE_H */
