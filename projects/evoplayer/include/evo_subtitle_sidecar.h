#ifndef EVO_SUBTITLE_SIDECAR_H
#define EVO_SUBTITLE_SIDECAR_H

#include <string.h>
#include <strings.h>

/* The suffix starts at the dot immediately after the complete movie stem. */
static inline const char *evo_srt_sidecar_suffix(const char *name, const char *stem)
{
    const size_t stem_len = strlen(stem);
    const size_t name_len = strlen(name);
    if (!stem_len || name_len < stem_len || name_len - stem_len < 4 ||
        strncmp(name, stem, stem_len) != 0 || name[stem_len] != '.' ||
        strcasecmp(name + name_len - 4, ".srt") != 0)
        return NULL;
    return name + stem_len;
}

#endif
