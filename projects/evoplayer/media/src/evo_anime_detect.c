/* evo_anime_detect.c - see evo_anime_detect.h. */
#include "evo_anime_detect.h"

#include <string.h>

/* ASCII lower-case copy of the last path component (or the whole string). */
static void lower_name(const char *s, char *out, size_t cap, int last_component)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!s)
        return;
    if (last_component) {
        const char *q = strchr(s, '?');                 /* a URL's query is not the name */
        const char *end = q ? q : s + strlen(s);
        const char *slash = end;
        while (slash > s && slash[-1] != '/')
            slash--;
        s = slash;
        size_t n = (size_t)(end - s);
        if (n >= cap)
            n = cap - 1;
        for (size_t i = 0; i < n; ++i) {
            const char c = s[i];
            out[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
        }
        out[n] = 0;
        return;
    }
    size_t i = 0;
    for (; s[i] && i + 1 < cap; ++i) {
        const char c = s[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    out[i] = 0;
}

static int is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

/* "[abcd1234]" anywhere: the CRC32 tag fansub releases carry. */
static int has_crc_tag(const char *s)
{
    for (const char *p = strchr(s, '['); p; p = strchr(p + 1, '[')) {
        int n = 0;
        while (n < 8 && is_hex(p[1 + n]))
            n++;
        if (n == 8 && p[9] == ']')
            return 1;
    }
    return 0;
}

/* " - 05", " - 112", " - 05v2": an episode after a dash, the fansub way. */
static int has_dash_episode(const char *s)
{
    for (const char *p = strstr(s, " - "); p; p = strstr(p + 1, " - ")) {
        const char *d = p + 3;
        int n = 0;
        while (d[n] >= '0' && d[n] <= '9')
            n++;
        if (n >= 2 && n <= 4 && (d[n] == ' ' || d[n] == '.' || d[n] == 'v' || d[n] == '[' || d[n] == '(' || d[n] == 0))
            return 1;
    }
    return 0;
}

static int known_group(const char *s)
{
    static const char *const groups[] = {
        "[subsplease]", "[erai-raws]", "[horriblesubs]", "[judas]", "[asw]", "[ember]",
        "[sallysubs]", "[commie]", "[gjm]", "[damedesuyo]", "[kawaiika-raws]", "[nc-raws]",
        "[yameii]", "[anime time]", "[varyg]", "[toonshub]", "[golumpa]", "[beatrice-raws]",
        "[moozzi2]", "[kametsu]", "[sakurato]", "[ohys-raws]", "[leopard-raws]", "[cleo]",
        "[smol]", "[sokudo]", "[neko-raws]", "[db]", NULL };
    for (int i = 0; groups[i]; ++i)
        if (strstr(s, groups[i]))
            return 1;
    return 0;
}

static int name_is_anime(const char *raw, int last_component)
{
    char s[512];
    lower_name(raw, s, sizeof s, last_component);
    if (!s[0])
        return 0;
    if (known_group(s))
        return 1;
    /* "[Group] Title - 05 ..." or "[Group] Title [ABCD1234]" */
    if (s[0] == '[') {
        const char *close = strchr(s, ']');
        if (close && close - s >= 2 && close - s <= 40 && (has_dash_episode(close) || has_crc_tag(close)))
            return 1;
    }
    return 0;
}

int evo_content_is_anime(const char *provider, const char *item_id,
                         const char *path, const char *title)
{
    (void)provider;
    if (item_id && item_id[0]) {
        char id[256];
        lower_name(item_id, id, sizeof id, 0);
        static const char *const prefixes[] = { "kitsu:", "mal:", "anilist:", "anidb:", "anime:" };
        for (const char *token = id; token; ) {
            for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; ++i) {
                if (!strncmp(token, prefixes[i], strlen(prefixes[i])))
                    return 1;
            }
            token = strchr(token, ':');
            if (token) ++token;
        }
    }
    if (path && path[0]) {
        char full[1024];
        const char *scheme = strstr(path, "://");
        if (scheme) {
            /* The URL's host is not a directory. */
            const char *first = strpbrk(scheme + 3, "/?#");
            path = first && *first == '/' ? first : "";
        }
        lower_name(path, full, sizeof full, 0);
        const char *q = strchr(full, '?');
        if (q)
            full[q - full] = 0;
        if (strstr(full, "/anime/") || strstr(full, "/animes/") || strstr(full, "/anime series/"))
            return 1;
        if (name_is_anime(path, 1))
            return 1;
    }
    if (title && title[0] && name_is_anime(title, 0))
        return 1;
    return 0;
}
