#ifndef EVO_HEVC_AU_H
#define EVO_HEVC_AU_H

#include <stdint.h>

/* Copy the base-layer access unit into a separate buffer of at least size
 * bytes. Original bytes remain available to the Dolby Vision parser. */
int evo_hevc_copy_base_layer(uint8_t *dst, const uint8_t *au, int size,
                             int *stripped, int *dups);

#endif
