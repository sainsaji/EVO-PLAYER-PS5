/* #376 LSFG 3.1 pack loader and pass graph. See evo_lsfg.h.
 *
 * The graph below is lsfg-vk's framegen/v3.1 (MIT, (c) 2025 lsfg-vk) restated
 * as data: every descriptor in the order its Vulkan descriptor set binds it,
 * every dispatch size, and the history rotations (frame % 2, frame % 3). */
#include "evo_lsfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void evo_boot_log(const char *fmt, ...);

/* ---- pack ------------------------------------------------------------- */

enum { PACK_HEADER = 48, PACK_RECORD = 168 };

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int evo_lsfg_pack_load(evo_lsfg_pack_t *pack, const char *path)
{
    memset(pack, 0, sizeof(*pack));
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < PACK_HEADER || size > 16L * 1024 * 1024) {
        fclose(f);
        evo_boot_log("lsfg: %s has a bad size (%ld)", path, size);
        return -2;
    }
    uint8_t *data = (uint8_t *)malloc((size_t)size);
    if (!data) {
        fclose(f);
        return -3;
    }
    size_t got = fread(data, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size || memcmp(data, "EVOLSFG1", 8) != 0 || rd32(data + 8) != 1u) {
        evo_boot_log("lsfg: %s is not an EVO LSFG pack (version 1)", path);
        free(data);
        return -4;
    }
    const uint32_t n = rd32(data + 12);
    const uint32_t isa_total = rd32(data + 20);
    const size_t blob_at = PACK_HEADER + (size_t)n * PACK_RECORD;
    if (n == 0u || n > 256u || blob_at + isa_total != (size_t)size) {
        evo_boot_log("lsfg: %s is truncated (n=%u isa=%u size=%ld)", path, n, isa_total, size);
        free(data);
        return -5;
    }
    evo_lsfg_pass_t *passes = (evo_lsfg_pass_t *)malloc(n * sizeof(*passes));
    if (!passes) {
        free(data);
        return -3;
    }
    memset(passes, 0, n * sizeof(*passes));
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *r = data + PACK_HEADER + (size_t)i * PACK_RECORD;
        evo_lsfg_pass_t *p = &passes[i];
        memcpy(p->name, r, 15);
        const uint8_t *w = r + 16;
        p->rsrc1 = rd32(w + 0);
        p->rsrc2 = rd32(w + 4);
        p->rsrc3 = rd32(w + 8);
        p->user_sgprs = rd32(w + 12);
        p->num_thread[0] = rd32(w + 16);
        p->num_thread[1] = rd32(w + 20);
        p->num_thread[2] = rd32(w + 24);
        p->wave32 = rd32(w + 28);
        p->table_slot = (int32_t)rd32(w + 32);
        p->global_slot = (int32_t)rd32(w + 36);
        p->lds_bytes = rd32(w + 40);
        p->table_dwords = rd32(w + 44);
        p->isa_offset = rd32(w + 48);
        p->isa_bytes = rd32(w + 52);
        const uint8_t *b = w + 56;
        for (int j = 0; j < EVO_LSFG_MAX_BINDINGS; ++j) {
            p->bind[j].kind = b[4 * j];
            p->bind[j].count = b[4 * j + 1];
            p->bind[j].offset_dw = (uint16_t)(b[4 * j + 2] | (b[4 * j + 3] << 8));
            if (p->bind[j].kind)
                p->n_bindings = (uint8_t)(j + 1);
        }
        if (p->isa_offset + p->isa_bytes > isa_total || p->isa_bytes == 0u ||
            p->user_sgprs > 16u || p->table_slot < 0 || p->table_slot >= (int32_t)p->user_sgprs ||
            p->table_dwords > 256u) {
            evo_boot_log("lsfg: pack pass %u (%s) is malformed", i, p->name);
            free(passes);
            free(data);
            return -6;
        }
        p->isa = data + blob_at + p->isa_offset;
    }
    pack->loaded = 1;
    pack->n_passes = n;
    pack->precision = rd32(data + 16);
    memcpy(pack->dll_version, data + 24, 23);
    pack->passes = passes;
    pack->file = data;
    pack->file_bytes = (size_t)size;
    pack->isa_total = isa_total;
    return 0;
}

int evo_lsfg_pack_find(const evo_lsfg_pack_t *pack, const char *name)
{
    for (uint32_t i = 0; pack && i < pack->n_passes; ++i)
        if (strncmp(pack->passes[i].name, name, sizeof(pack->passes[i].name)) == 0)
            return (int)i;
    return -1;
}

/* ---- images ----------------------------------------------------------- */

static uint32_t img_pitch(uint32_t w, uint8_t fmt)
{
    const uint32_t bpp = fmt == EVO_LSFG_FMT_R8 ? 1u : fmt == EVO_LSFG_FMT_RGBA8 ? 4u : 8u;
    return (w * bpp + 255u) & ~255u;
}

static int add_img(evo_lsfg_graph_t *g, uint32_t w, uint32_t h, uint8_t fmt)
{
    if (g->n_img >= EVO_LSFG_MAX_IMAGES)
        return -1;
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    evo_lsfg_image_t *im = &g->img[g->n_img];
    im->w = w;
    im->h = h;
    im->fmt = fmt;
    im->pitch = img_pitch(w, fmt);
    im->bytes = (uint64_t)im->pitch * h;
    im->offset = g->block_bytes;
    g->block_bytes = (g->block_bytes + im->bytes + 0xffffu) & ~(uint64_t)0xffff;
    return g->n_img++;
}

static int need(const evo_lsfg_pack_t *pack, const char *name, int *out)
{
    *out = evo_lsfg_pack_find(pack, name);
    if (*out < 0) {
        evo_boot_log("lsfg: pack has no pass %s", name);
        return -1;
    }
    return 0;
}

int evo_lsfg_graph_build(evo_lsfg_graph_t *g, const evo_lsfg_pack_t *pack,
                         uint32_t src_w, uint32_t src_h, float flow_scale)
{
    memset(g, 0, sizeof(*g));
    g->src_w = src_w;
    g->src_h = src_h;
    g->flow_scale = flow_scale;
    /* lsfg-vk: extent / (1 / flow_scale), truncated. */
    g->flow_w = (uint32_t)((float)src_w * flow_scale);
    g->flow_h = (uint32_t)((float)src_h * flow_scale);
    if ((g->flow_h >> 6) < 2u || (g->flow_w >> 6) < 2u)
        return -2;

    char name[16];
    int rc = need(pack, "mipmaps", &g->p_mipmaps) | need(pack, "generate", &g->p_generate);
    for (int i = 0; i < 4; ++i) {
        snprintf(name, sizeof(name), "alpha[%d]", i);
        rc |= need(pack, name, &g->p_alpha[i]);
    }
    for (int i = 0; i < 5; ++i) {
        snprintf(name, sizeof(name), "beta[%d]", i);
        rc |= need(pack, name, &g->p_beta[i]);
        snprintf(name, sizeof(name), "gamma[%d]", i);
        rc |= need(pack, name, &g->p_gamma[i]);
    }
    for (int i = 0; i < 10; ++i) {
        snprintf(name, sizeof(name), "delta[%d]", i);
        rc |= need(pack, name, &g->p_delta[i]);
    }
    if (rc)
        return -1;

    for (int i = 0; i < 7; ++i)
        g->mip[i] = add_img(g, g->flow_w >> i, g->flow_h >> i, EVO_LSFG_FMT_R8);
    uint32_t qw[7], qh[7];
    for (int l = 0; l < 7; ++l) {
        const uint32_t w = g->img[g->mip[l]].w, h = g->img[g->mip[l]].h;
        const uint32_t hw = (w + 1u) >> 1, hh = (h + 1u) >> 1;
        qw[l] = (hw + 1u) >> 1;
        qh[l] = (hh + 1u) >> 1;
        for (int k = 0; k < 2; ++k) {
            g->alpha[l].t1[k] = add_img(g, hw, hh, EVO_LSFG_FMT_RGBA8);
            g->alpha[l].t2[k] = add_img(g, hw, hh, EVO_LSFG_FMT_RGBA8);
        }
        for (int k = 0; k < 4; ++k) {
            g->alpha[l].t3[k] = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA8);
            for (int j = 0; j < 3; ++j)
                g->alpha[l].out[j][k] = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA8);
        }
    }
    for (int k = 0; k < 2; ++k) {
        g->beta.t1[k] = add_img(g, qw[0], qh[0], EVO_LSFG_FMT_RGBA8);
        g->beta.t2[k] = add_img(g, qw[0], qh[0], EVO_LSFG_FMT_RGBA8);
    }
    for (int k = 0; k < 6; ++k)
        g->beta.out[k] = add_img(g, qw[0] >> k, qh[0] >> k, EVO_LSFG_FMT_R8);
    for (int i = 0; i < 7; ++i) {
        const int l = 6 - i;
        for (int k = 0; k < 4; ++k) {
            g->gamma[i].t1[k] = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA8);
            g->gamma[i].t2[k] = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA8);
        }
        g->gamma[i].out = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA16F);
    }
    for (int k = 0; k < 3; ++k) {
        const int l = 2 - k;
        for (int j = 0; j < 4; ++j) {
            g->delta[k].t1[j] = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA8);
            g->delta[k].t2[j] = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA8);
        }
        g->delta[k].out1 = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA16F);
        g->delta[k].out2 = add_img(g, qw[l], qh[l], EVO_LSFG_FMT_RGBA16F);
    }
    for (int i = 0; i < g->n_img; ++i)
        if (g->img[i].w == 0u)
            return -3;
    return g->n_img > 0 && g->n_img < EVO_LSFG_MAX_IMAGES ? 0 : -3;
}

/* ---- dispatch lists ---------------------------------------------------- */

typedef struct {
    evo_lsfg_disp_t *out;
    int n, max, overflow;
} list_t;

static evo_lsfg_disp_t *begin(list_t *L, int pass, uint32_t w, uint32_t h, uint32_t tile)
{
    if (L->n >= L->max) {
        L->overflow = 1;
        return NULL;
    }
    evo_lsfg_disp_t *d = &L->out[L->n++];
    memset(d, 0, sizeof(*d));
    d->pass = pass;
    d->gx = (w + tile - 1u) / tile;
    d->gy = (h + tile - 1u) / tile;
    return d;
}

static void put(evo_lsfg_disp_t *d, uint8_t kind, int ref)
{
    if (d && d->n < (uint8_t)(sizeof(d->d) / sizeof(d->d[0]))) {
        d->d[d->n].kind = kind;
        d->d[d->n].ref = (int16_t)ref;
        d->n++;
    }
}
#define CB(d)      put(d, EVO_LSFG_BIND_CBUFFER, 0)
#define S(d, i)    put(d, EVO_LSFG_BIND_SAMPLER, i)
#define T(d, i)    put(d, EVO_LSFG_BIND_TEXTURE, i)
#define W(d, i)    put(d, EVO_LSFG_BIND_STORAGE, i)
#define T4(d, a)   do { for (int q_ = 0; q_ < 4; ++q_) T(d, (a)[q_]); } while (0)
#define W4(d, a)   do { for (int q_ = 0; q_ < 4; ++q_) W(d, (a)[q_]); } while (0)

static uint32_t iw(const evo_lsfg_graph_t *g, int id) { return g->img[id].w; }
static uint32_t ih(const evo_lsfg_graph_t *g, int id) { return g->img[id].h; }

int evo_lsfg_analysis(const evo_lsfg_graph_t *g, uint64_t frame,
                      evo_lsfg_disp_t *out, int max)
{
    list_t L = { out, 0, max, 0 };
    const int f3 = (int)(frame % 3u);
    evo_lsfg_disp_t *d;

    /* mipmaps: 32x32 groups, each thread 2x2 -> (w + 63) >> 6 */
    d = begin(&L, g->p_mipmaps, iw(g, g->mip[0]), ih(g, g->mip[0]), 64u);
    if (d) d->cb = (evo_lsfg_cb_key_t){ EVO_LSFG_CB_ZERO, 0, 0 };
    CB(d); S(d, 0); T(d, EVO_LSFG_REF_CURR);
    for (int i = 0; i < 7; ++i) W(d, g->mip[i]);

    /* alpha, coarsest level first (lsfg-vk: alpha.at(6 - i)) */
    for (int i = 0; i < 7; ++i) {
        const int l = 6 - i;
        const int h0 = g->alpha[l].t1[0];
        const int q0 = g->alpha[l].t3[0];
        d = begin(&L, g->p_alpha[0], iw(g, h0), ih(g, h0), 8u);
        S(d, 0); T(d, g->mip[l]); W(d, g->alpha[l].t1[0]); W(d, g->alpha[l].t1[1]);
        d = begin(&L, g->p_alpha[1], iw(g, h0), ih(g, h0), 8u);
        S(d, 0); T(d, g->alpha[l].t1[0]); T(d, g->alpha[l].t1[1]);
        W(d, g->alpha[l].t2[0]); W(d, g->alpha[l].t2[1]);
        d = begin(&L, g->p_alpha[2], iw(g, q0), ih(g, q0), 8u);
        S(d, 0); T(d, g->alpha[l].t2[0]); T(d, g->alpha[l].t2[1]); W4(d, g->alpha[l].t3);
        d = begin(&L, g->p_alpha[3], iw(g, q0), ih(g, q0), 8u);
        S(d, 0); T4(d, g->alpha[l].t3); W4(d, g->alpha[l].out[f3]);
    }

    /* beta, on alpha level 0's three-frame history */
    const int b0 = g->beta.t1[0];
    d = begin(&L, g->p_beta[0], iw(g, b0), ih(g, b0), 8u);
    S(d, 1);
    T4(d, g->alpha[0].out[(f3 + 1) % 3]);
    T4(d, g->alpha[0].out[(f3 + 2) % 3]);
    T4(d, g->alpha[0].out[f3]);
    W(d, g->beta.t1[0]); W(d, g->beta.t1[1]);
    d = begin(&L, g->p_beta[1], iw(g, b0), ih(g, b0), 8u);
    S(d, 0); T(d, g->beta.t1[0]); T(d, g->beta.t1[1]); W(d, g->beta.t2[0]); W(d, g->beta.t2[1]);
    d = begin(&L, g->p_beta[2], iw(g, b0), ih(g, b0), 8u);
    S(d, 0); T(d, g->beta.t2[0]); T(d, g->beta.t2[1]); W(d, g->beta.t1[0]); W(d, g->beta.t1[1]);
    d = begin(&L, g->p_beta[3], iw(g, b0), ih(g, b0), 8u);
    S(d, 0); T(d, g->beta.t1[0]); T(d, g->beta.t1[1]); W(d, g->beta.t2[0]); W(d, g->beta.t2[1]);
    d = begin(&L, g->p_beta[4], iw(g, b0), ih(g, b0), 32u);
    if (d) d->cb = (evo_lsfg_cb_key_t){ EVO_LSFG_CB_HALF, 0, 0 };
    CB(d); S(d, 0); T(d, g->beta.t2[0]); T(d, g->beta.t2[1]);
    for (int k = 0; k < 6; ++k) W(d, g->beta.out[k]);

    return L.overflow ? -1 : L.n;
}

int evo_lsfg_synthesis(const evo_lsfg_graph_t *g, uint64_t frame,
                       evo_lsfg_disp_t *out, int max)
{
    list_t L = { out, 0, max, 0 };
    const int f3 = (int)(frame % 3u);
    const int prev3 = (f3 + 2) % 3;
    evo_lsfg_disp_t *d;

    for (int i = 0; i < 7; ++i) {
        const int l = 6 - i;
        const int opt = i == 0 ? EVO_LSFG_REF_NULL : g->gamma[i - 1].out;
        const evo_lsfg_cb_key_t key = { EVO_LSFG_CB_PHASE, (uint8_t)(i == 0), 0 };
        const int e = g->gamma[i].t1[0];
        const uint32_t w = iw(g, e), h = ih(g, e);

        d = begin(&L, g->p_gamma[0], w, h, 8u);
        if (d) d->cb = key;
        CB(d); S(d, 1); S(d, 2);
        T4(d, g->alpha[l].out[prev3]); T4(d, g->alpha[l].out[f3]); T(d, opt);
        W(d, g->gamma[i].t1[0]); W(d, g->gamma[i].t1[1]); W(d, g->gamma[i].t1[2]);
        d = begin(&L, g->p_gamma[1], w, h, 8u);
        S(d, 0); T(d, g->gamma[i].t1[0]); T(d, g->gamma[i].t1[1]); T(d, g->gamma[i].t1[2]);
        W4(d, g->gamma[i].t2);
        d = begin(&L, g->p_gamma[2], w, h, 8u);
        S(d, 0); T4(d, g->gamma[i].t2); W4(d, g->gamma[i].t1);
        d = begin(&L, g->p_gamma[3], w, h, 8u);
        S(d, 0); T4(d, g->gamma[i].t1); W4(d, g->gamma[i].t2);
        d = begin(&L, g->p_gamma[4], w, h, 8u);
        if (d) d->cb = key;
        CB(d); S(d, 0); S(d, 2);
        T4(d, g->gamma[i].t2); T(d, opt); T(d, g->beta.out[l < 5 ? l : 5]);
        W(d, g->gamma[i].out);

        if (i < 4)
            continue;
        const int k = i - 4;
        const int o1 = i == 4 ? EVO_LSFG_REF_NULL : g->gamma[i - 1].out;
        const int o2 = k == 0 ? EVO_LSFG_REF_NULL : g->delta[k - 1].out1;
        const int o3 = k == 0 ? EVO_LSFG_REF_NULL : g->delta[k - 1].out2;
        const evo_lsfg_cb_key_t dkey = { EVO_LSFG_CB_PHASE, 0, (uint8_t)(k == 0) };
        const int *t1 = g->delta[k].t1, *t2 = g->delta[k].t2;

        d = begin(&L, g->p_delta[0], w, h, 8u);
        if (d) d->cb = dkey;
        CB(d); S(d, 1); S(d, 2);
        T4(d, g->alpha[l].out[prev3]); T4(d, g->alpha[l].out[f3]); T(d, o1);
        W(d, t1[0]); W(d, t1[1]); W(d, t1[2]);
        d = begin(&L, g->p_delta[1], w, h, 8u);
        S(d, 0); T(d, t1[0]); T(d, t1[1]); T(d, t1[2]); W4(d, t2);
        d = begin(&L, g->p_delta[2], w, h, 8u);
        S(d, 0); T4(d, t2); W4(d, t1);
        d = begin(&L, g->p_delta[3], w, h, 8u);
        S(d, 0); T4(d, t1); W4(d, t2);
        d = begin(&L, g->p_delta[4], w, h, 8u);
        if (d) d->cb = dkey;
        CB(d); S(d, 0); S(d, 2); T4(d, t2); T(d, o1); T(d, g->beta.out[l]);
        W(d, g->delta[k].out1);
        d = begin(&L, g->p_delta[5], w, h, 8u);
        if (d) d->cb = dkey;
        CB(d); S(d, 1); S(d, 2);
        T4(d, g->alpha[l].out[prev3]); T4(d, g->alpha[l].out[f3]); T(d, o1); T(d, o2);
        W(d, t2[0]); W(d, t2[1]);
        d = begin(&L, g->p_delta[6], w, h, 8u);
        S(d, 0); T(d, t2[0]); T(d, t2[1]); W(d, t1[0]); W(d, t1[1]);
        d = begin(&L, g->p_delta[7], w, h, 8u);
        S(d, 0); T(d, t1[0]); T(d, t1[1]); W(d, t2[0]); W(d, t2[1]);
        d = begin(&L, g->p_delta[8], w, h, 8u);
        S(d, 0); T(d, t2[0]); T(d, t2[1]); W(d, t1[0]); W(d, t1[1]);
        d = begin(&L, g->p_delta[9], w, h, 8u);
        if (d) d->cb = dkey;
        CB(d); S(d, 0); S(d, 2); T(d, t1[0]); T(d, t1[1]); T(d, o3);
        W(d, g->delta[k].out2);
    }

    /* generate: 16x16 groups at the source size; (older, newer) real frames */
    d = begin(&L, g->p_generate, g->src_w, g->src_h, 16u);
    if (d) d->cb = (evo_lsfg_cb_key_t){ EVO_LSFG_CB_PHASE, 0, 0 };
    CB(d); S(d, 0); S(d, 2);
    T(d, EVO_LSFG_REF_PREV); T(d, EVO_LSFG_REF_CURR);
    T(d, g->gamma[6].out); T(d, g->delta[2].out1); T(d, g->delta[2].out2);
    W(d, EVO_LSFG_REF_OUT);

    return L.overflow ? -1 : L.n;
}

void evo_lsfg_constants(evo_lsfg_constants_t *c, const evo_lsfg_graph_t *g,
                        evo_lsfg_cb_key_t key, float phase, int hdr)
{
    memset(c, 0, sizeof(*c));
    c->first_iter = key.first_iter;
    c->first_iter_s = key.first_iter_s;
    c->advanced_color_kind = hdr ? 2u : 0u;
    c->hdr_support = hdr ? 1u : 0u;
    c->resolution_inv_scale = g->flow_scale > 0.0f ? 1.0f / g->flow_scale : 1.0f;
    c->timestamp = key.time == EVO_LSFG_CB_HALF ? 0.5f
                 : key.time == EVO_LSFG_CB_PHASE ? phase : 0.0f;
    c->ui_threshold = 0.5f;
}
