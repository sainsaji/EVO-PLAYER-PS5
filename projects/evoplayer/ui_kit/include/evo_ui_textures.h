/*
 * evo_ui_textures.h - decoded pictures the kit screens draw, by name.
 *
 * Provider artwork (posters, backdrops, logos, headshots) is downloaded and
 * decoded by the art registry (evo_provider_art.cpp), stored here under an
 * "evo:mem/..." key, and read back by the provider screen each frame it
 * fills the kit's parameters. The kit uploads its own GPU copy from these
 * pixels, so this store is CPU memory only.
 *
 * Pixels are kept premultiplied RGBA (0xAABBGGRR in a uint32_t), the format
 * every kit image takes. Main thread only: the registry's decode step and the
 * screens both run on it.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Store `bgra` (straight alpha, 0xAABBGGRR) under `key`, replacing any picture
 * already there. Copies the pixels. */
void evo_ui_tex_set(const char *key, const uint32_t *bgra, int w, int h);

/* The premultiplied pixels stored under `key`, or NULL. Valid until the key is
 * set again or dropped. */
const uint32_t *evo_ui_tex_pixels(const char *key, int *w, int *h);

/* Forget `key`. Nothing happens for a key that is not there. */
void evo_ui_tex_drop(const char *key);

#ifdef __cplusplus
}
#endif
