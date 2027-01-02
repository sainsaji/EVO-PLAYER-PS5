/*
 * evo_fail_screen.c - see evo_fail_screen.h.
 */
#include "evo_fail_screen.h"
#include "evo_font8x8.h"

#include <stddef.h>

/* 0xAABBGGRR */
#define FS_BG     0xFF1A1110u   /* near-black blue */
#define FS_TITLE  0xFFFFFFFFu
#define FS_TEXT   0xFFC8C0B8u
#define FS_ACCENT 0xFF3C8CFFu   /* amber bar */

static void fs_fill(uint32_t *fb, int w, int h, int x, int y, int rw, int rh, uint32_t c)
{
    for (int j = y < 0 ? 0 : y; j < y + rh && j < h; ++j)
        for (int i = x < 0 ? 0 : x; i < x + rw && i < w; ++i)
            fb[(size_t)j * (size_t)w + (size_t)i] = c;
}

/* One glyph, each font pixel drawn as a `scale` x `scale` block. */
static void fs_glyph(uint32_t *fb, int w, int h, int x, int y, unsigned char ch, int scale, uint32_t c)
{
    if (ch >= 128) ch = '?';
    for (int row = 0; row < 8; ++row) {
        unsigned bits = font8x8_basic[ch][row];
        for (int col = 0; col < 8; ++col)
            if (bits & (1u << col))
                fs_fill(fb, w, h, x + col * scale, y + row * scale, scale, scale, c);
    }
}

/* Draw `s` from (x, y), wrapping at word boundaries inside `max_w` pixels.
 * Returns the y below the last line. */
static int fs_text(uint32_t *fb, int w, int h, int x, int y, int max_w, const char *s, int scale, uint32_t c)
{
    const int adv = 8 * scale, line = 11 * scale;
    const int per_line = max_w / adv > 0 ? max_w / adv : 1;
    if (!s) return y;
    while (*s) {
        /* Take as many whole words as fit. */
        int n = 0, cut = 0;
        while (s[n] && s[n] != '\n' && n < per_line) {
            if (s[n] == ' ') cut = n;
            ++n;
        }
        if (s[n] && s[n] != '\n' && s[n] != ' ' && cut > 0) n = cut;
        for (int i = 0; i < n; ++i)
            fs_glyph(fb, w, h, x + i * adv, y, (unsigned char)s[i], scale, c);
        y += line;
        s += n;
        while (*s == ' ' || *s == '\n') ++s;
    }
    return y;
}

void evo_fail_screen_draw(uint32_t *fb, int w, int h, const char *reason)
{
    if (!fb || w <= 0 || h <= 0) return;
    fs_fill(fb, w, h, 0, 0, w, h, FS_BG);

    /* Sized for the TV: 4 px font pixels at 1080p, 8 at 4K. */
    const int scale = h >= 2000 ? 8 : h >= 1000 ? 4 : 2;
    const int x = w / 10, max_w = w - 2 * x;
    int y = h / 4;

    fs_fill(fb, w, h, x, y - 3 * scale, 6 * scale, 30 * scale, FS_ACCENT);
    const int tx = x + 14 * scale;
    y = fs_text(fb, w, h, tx, y, max_w - 14 * scale, "EVO Player could not start its interface", scale + scale / 2, FS_TITLE);
    y += 8 * scale;
    y = fs_text(fb, w, h, tx, y, max_w - 14 * scale, reason && *reason ? reason : "The reason is in evo.log.", scale, FS_TEXT);
    y += 8 * scale;
    fs_text(fb, w, h, tx, y, max_w - 14 * scale,
            "Press the PS button to close EVO Player. If this keeps happening, reinstall it and "
            "send /mnt/usb0/evo.log with your report.", scale, FS_TEXT);
}
