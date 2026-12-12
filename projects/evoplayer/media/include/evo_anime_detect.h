#ifndef EVO_ANIME_DETECT_H
#define EVO_ANIME_DETECT_H

/*
 * Is what is playing anime? For UPSCALING: AUTO, which gives anime the AI
 * (Anime4K) upscaler and everything else the sharp (FSR) one.
 *
 * Only what is cheap and certain, from the strings EVO already has:
 *   - a provider id from an anime catalogue: Stremio/Nuvio ids "kitsu:",
 *     "mal:", "anilist:", "anidb:", or the "anime" type;
 *   - the fansub release name: "[Group] Title - 05 (1080p) [ABCD1234].mkv"
 *     (a bracketed group first, then an episode number after " - ", or a
 *     CRC32 tag), or a known anime release group;
 *   - a folder called "anime" in a local or network path.
 * When none matches it is not anime; the user can still pick AI by hand.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Any argument may be NULL. 1 = anime, 0 = not known to be. */
int evo_content_is_anime(const char *provider, const char *item_id,
                         const char *path, const char *title);

#ifdef __cplusplus
}
#endif

#endif
