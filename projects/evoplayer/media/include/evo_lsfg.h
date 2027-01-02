#ifndef EVO_LSFG_H
#define EVO_LSFG_H
/*
 * #376 LSFG 3.1 (Lossless Scaling Frame Generation) as a Motion Smoothing
 * backend, from a pack the user builds from their OWN Lossless.dll with
 * tools/lsfg_pack.py. EVO ships no LSFG code, shaders or weights; without
 * /data/evoplayer/lsfg/lsfg31.bin this backend does not exist.
 *
 * This file is GPU-free: it loads the pack and describes the pass graph (which
 * pass, which images in which descriptor slot, how many groups) as data. The
 * AGC runtime turns each evo_lsfg_disp_t into descriptors and a dispatch.
 *
 * The graph is ported by hand from lsfg-vk's framegen/v3.1 (MIT, (c) 2025
 * lsfg-vk): mipmaps -> alpha x7 -> beta once per real frame ("analysis"), then
 * gamma x7 + delta x3 + generate once per generated frame ("synthesis").
 */
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    EVO_LSFG_BIND_CBUFFER = 1,
    EVO_LSFG_BIND_SAMPLER = 2,
    EVO_LSFG_BIND_TEXTURE = 3,
    EVO_LSFG_BIND_STORAGE = 4,
    EVO_LSFG_MAX_BINDINGS = 24,
};

typedef struct evo_lsfg_pass {
    char     name[16];
    uint32_t rsrc1, rsrc2, rsrc3, user_sgprs;
    uint32_t num_thread[3];
    uint32_t wave32;
    int32_t  table_slot;          /* user SGPR holding the descriptor table */
    int32_t  global_slot;
    uint32_t lds_bytes;
    uint32_t table_dwords;
    uint32_t isa_offset, isa_bytes;
    uint8_t  n_bindings;
    struct { uint8_t kind, count; uint16_t offset_dw; } bind[EVO_LSFG_MAX_BINDINGS];
    const uint8_t *isa;           /* into the loaded pack */
    uint64_t code_addr;           /* set by the runtime once placed */
} evo_lsfg_pass_t;

typedef struct evo_lsfg_pack {
    int              loaded;
    uint32_t         n_passes;
    uint32_t         precision;   /* 0 fp32, 1 fp16 */
    char             dll_version[24];
    evo_lsfg_pass_t *passes;
    uint8_t         *file;        /* whole file, owns the ISA */
    size_t           file_bytes;
    uint32_t         isa_total;
} evo_lsfg_pack_t;

/* 0 = loaded; <0 = missing or malformed (reason logged). */
int  evo_lsfg_pack_load(evo_lsfg_pack_t *pack, const char *path);
int  evo_lsfg_pack_find(const evo_lsfg_pack_t *pack, const char *name);

/* ---- images ---------------------------------------------------------- */
/* Every LSFG image is linear with a 256-byte aligned row pitch (the CPU can
 * read any of them back); only the generated frame is tiled. */
enum {
    EVO_LSFG_FMT_R8 = 0,
    EVO_LSFG_FMT_RGBA8 = 1,
    EVO_LSFG_FMT_RGBA16F = 2,
};

/* Image references in a dispatch. Images >= 0 index evo_lsfg_graph_t.img. */
enum {
    EVO_LSFG_REF_NULL = -1,       /* a zero descriptor (lsfg-vk's unset optional) */
    EVO_LSFG_REF_PREV = -2,       /* the older real frame (EVO's frame A) */
    EVO_LSFG_REF_CURR = -3,       /* the newer real frame (frame B) */
    EVO_LSFG_REF_OUT  = -4,       /* the generated frame (RGBA8, source size) */
};
/* Samplers (all bilinear): 0 clamp-to-border transparent black, 1 clamp-to-
 * border opaque white, 2 clamp-to-edge. */
/* Constant buffers: timestamp source + firstIter + firstIterS. */
enum {
    EVO_LSFG_CB_ZERO = 0,         /* t = 0 */
    EVO_LSFG_CB_HALF = 1,         /* t = 0.5 (beta[4]) */
    EVO_LSFG_CB_PHASE = 2,        /* t = the generated frame's phase */
};

#define EVO_LSFG_MAX_IMAGES 320   /* the quality graph uses 250 */

typedef struct evo_lsfg_image {
    uint32_t w, h;
    uint8_t  fmt;
    uint32_t pitch;               /* bytes per row */
    uint64_t offset;              /* into the LSFG image block */
    uint64_t bytes;
} evo_lsfg_image_t;

typedef struct evo_lsfg_graph {
    uint32_t src_w, src_h;
    uint32_t flow_w, flow_h;
    float    flow_scale;
    int      n_img;
    evo_lsfg_image_t img[EVO_LSFG_MAX_IMAGES];
    uint64_t block_bytes;
    /* image ids */
    int mip[7];
    struct { int t1[2], t2[2], t3[4], out[3][4]; } alpha[7];
    struct { int t1[2], t2[2], out[6]; } beta;
    struct { int t1[4], t2[4], out; } gamma[7];
    struct { int t1[4], t2[4], out1, out2; } delta[3];
    /* pass indices into the pack, resolved by evo_lsfg_graph_build */
    int p_mipmaps, p_alpha[4], p_beta[5], p_gamma[5], p_delta[10], p_generate;
} evo_lsfg_graph_t;

typedef struct evo_lsfg_ref {
    uint8_t kind;                 /* EVO_LSFG_BIND_* */
    int16_t ref;                  /* image / sampler / cbuffer id */
} evo_lsfg_ref_t;

typedef struct evo_lsfg_cb_key {
    uint8_t time;                 /* EVO_LSFG_CB_* */
    uint8_t first_iter, first_iter_s;
} evo_lsfg_cb_key_t;

typedef struct evo_lsfg_disp {
    int            pass;          /* index into pack->passes */
    uint32_t       gx, gy;
    uint8_t        n;             /* descriptors in table order */
    evo_lsfg_ref_t d[40];
    evo_lsfg_cb_key_t cb;
} evo_lsfg_disp_t;

/* Sizes every image for a (src_w x src_h) source at `flow_scale`, resolves the
 * quality model's passes. 0 = ok; <0 = a pass is missing from the pack. */
int evo_lsfg_graph_build(evo_lsfg_graph_t *g, const evo_lsfg_pack_t *pack,
                         uint32_t src_w, uint32_t src_h, float flow_scale);

/* The dispatch lists. `frame` counts real frames (history rotation). Return
 * the number written (at most `max`), or <0 if `max` is too small. */
int evo_lsfg_analysis(const evo_lsfg_graph_t *g, uint64_t frame,
                      evo_lsfg_disp_t *out, int max);
int evo_lsfg_synthesis(const evo_lsfg_graph_t *g, uint64_t frame,
                       evo_lsfg_disp_t *out, int max);

/* The 48-byte constant buffer every pass with a cbuffer binding reads. */
typedef struct evo_lsfg_constants {
    uint32_t input_offset[2];
    uint32_t first_iter, first_iter_s;
    uint32_t advanced_color_kind, hdr_support;
    float    resolution_inv_scale, timestamp, ui_threshold;
    uint32_t pad[3];
} evo_lsfg_constants_t;

void evo_lsfg_constants(evo_lsfg_constants_t *c, const evo_lsfg_graph_t *g,
                        evo_lsfg_cb_key_t key, float phase, int hdr);

#ifdef __cplusplus
}
#endif

#endif /* EVO_LSFG_H */
