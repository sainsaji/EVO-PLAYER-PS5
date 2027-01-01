#include "evo_hevc_au.h"

#include <string.h>

/* Minimal RBSP bit reader for parameter-set IDs: skips emulation prevention
 * bytes (00 00 03) and records incomplete fields. */
typedef struct { const uint8_t *p; int n, byte, bit, zeros, incomplete; } ps_bits;

static int ps_bit(ps_bits *b)
{
    if (b->byte >= b->n) {
        b->incomplete = 1;
        return 0;
    }
    if (b->bit == 0 && b->zeros >= 2 && b->p[b->byte] == 3) {   /* emulation prevention */
        b->byte++;
        b->zeros = 0;
        if (b->byte >= b->n) {
            b->incomplete = 1;
            return 0;
        }
    }
    const int v = (b->p[b->byte] >> (7 - b->bit)) & 1;
    if (++b->bit == 8) {
        b->zeros = b->p[b->byte] == 0 ? b->zeros + 1 : 0;
        b->bit = 0;
        b->byte++;
    }
    return v;
}

static unsigned ps_u(ps_bits *b, int n)
{
    unsigned v = 0;
    while (n-- > 0)
        v = (v << 1) | (unsigned)ps_bit(b);
    return v;
}

static unsigned ps_ue(ps_bits *b)
{
    int lz = 0;
    while (lz < 31 && !ps_bit(b))
        lz++;
    return ((1u << lz) - 1) + ps_u(b, lz);
}

/* The ID a VPS (32), SPS (33) or PPS (34) defines; payload = after the NAL
 * header. */
static int hevc_ps_id(int type, const uint8_t *payload, int len)
{
    ps_bits b = { payload, len, 0, 0, 0, 0 };
    if (type == 32 || type == 34) {
        const unsigned id = type == 32 ? ps_u(&b, 4) : ps_ue(&b);
        return b.incomplete || id > 63 ? -1 : (int)id;
    }
    /* SPS: vps id, max_sub_layers_minus1, temporal_id_nesting, then
     * profile_tier_level(1, max_sub_layers_minus1), then the SPS id. */
    ps_u(&b, 4);
    const unsigned subs = ps_u(&b, 3);
    ps_u(&b, 1);
    ps_u(&b, 32); ps_u(&b, 32); ps_u(&b, 32);       /* general PTL, 96 bits */
    unsigned prof[8] = {0}, lvl[8] = {0};
    for (unsigned i = 0; i < subs; i++) {
        prof[i] = ps_u(&b, 1);
        lvl[i]  = ps_u(&b, 1);
    }
    if (subs > 0)
        for (unsigned i = subs; i < 8; i++)
            ps_u(&b, 2);
    for (unsigned i = 0; i < subs; i++) {
        if (prof[i]) { ps_u(&b, 32); ps_u(&b, 32); ps_u(&b, 24); }   /* 88 bits */
        if (lvl[i])  ps_u(&b, 8);
    }
    const unsigned id = ps_ue(&b);
    return b.incomplete || id > 15 ? -1 : (int)id;
}

/*
 * Copy an HEVC access unit into the decoder's input slot, cleaned of two
 * things sceVideodec2 does not cope with:
 *
 * - NAL units of types 48-63. "Unspecified" in the standard, which a
 *   conforming decoder must ignore - and Dolby Vision lives there: the RPU in
 *   62 and, in profile 7 (UHD Blu-ray remuxes), the whole enhancement layer
 *   in 63. The PS5 decodes the base layer only.
 *
 * - A parameter set that a later one in the same AU replaces (same type,
 *   layer and ID). hevc_mp4toannexb puts the hvcC copy in front of every
 *   IRAP; a stream that carries its own in-band - every UHD Blu-ray remux -
 *   then holds each set twice, and where the encoder changed a PPS since the
 *   header was written, two different PPS 0 in one AU. The decoder refuses
 *   that IRAP (0x811d0301) and every picture up to the next one is lost:
 *   hardware 2026-10-01, Avengers: Endgame UHD remux, 126 of 300 frames
 *   gone and green/black blocks after a seek. Keeping the last of each is
 *   exactly what the stream means - the in-band set, nearest the slice.
 *
 * Start codes are kept as found, so the output is never longer than the
 * input. Returns the bytes written.
 */
#define AU_MAX_NALS 512

int evo_hevc_copy_base_layer(uint8_t *dst, const uint8_t *au, int size,
                             int *stripped, int *dups)
{
    int sc_at[AU_MAX_NALS], nal_at[AU_MAX_NALS], end_at[AU_MAX_NALS];
    uint32_t key[AU_MAX_NALS];
    int count = 0;
    *stripped = 0;
    *dups = 0;

    int sc = -1, nal = -1;
    for (int i = 0; i + 3 <= size; i++) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            sc = (i > 0 && au[i - 1] == 0) ? i - 1 : i;
            nal = i + 3;
            break;
        }
    }
    if (nal < 0) {                          /* not Annex B: pass through */
        memcpy(dst, au, (size_t)size);
        return size;
    }
    /* Pass 1: where each NAL unit is, and a key for each parameter set. */
    while (nal < size && count < AU_MAX_NALS) {
        int next_sc = size, next_nal = -1;
        for (int j = nal; j + 3 <= size; j++) {
            if (au[j] == 0 && au[j + 1] == 0 && au[j + 2] == 1) {
                next_sc  = (j > nal && au[j - 1] == 0) ? j - 1 : j;
                next_nal = j + 3;
                break;
            }
        }
        const int type = (au[nal] >> 1) & 0x3f;
        sc_at[count]  = sc;
        nal_at[count] = nal;
        end_at[count] = next_sc;
        key[count]    = 0;
        if (type >= 32 && type <= 34 && nal + 2 < next_sc) {
            const unsigned layer = ((au[nal] & 1u) << 5) | (au[nal + 1] >> 3);
            const int id = hevc_ps_id(type, au + nal + 2, next_sc - nal - 2);
            if (id >= 0)
                key[count] = 0x80000000u | ((uint32_t)type << 24) | (layer << 16) | (unsigned)id;
        }
        count++;
        if (next_nal < 0)
            break;
        sc  = next_sc;
        nal = next_nal;
    }
    if (count == AU_MAX_NALS && nal < size) {   /* pathological: copy untouched */
        memcpy(dst, au, (size_t)size);
        return size;
    }
    /* Pass 2: copy what the decoder should see. */
    int o = 0;
    for (int k = 0; k < count; k++) {
        const int type = (au[nal_at[k]] >> 1) & 0x3f;
        if (type >= 48) {
            (*stripped)++;
            continue;
        }
        if (key[k]) {
            int replaced = 0;
            for (int m = k + 1; m < count && !replaced; m++)
                replaced = key[m] == key[k];
            if (replaced) {
                (*dups)++;
                continue;
            }
        }
        memcpy(dst + o, au + sc_at[k], (size_t)(end_at[k] - sc_at[k]));
        o += end_at[k] - sc_at[k];
    }
    return o;
}
