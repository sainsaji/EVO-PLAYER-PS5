#include "evo_agc_runtime.h"
#include "evo_agc_upscale_key.h"
#include "evo_agc_pack_uv.h"
#include "pp_video_geometry.h"
#include "evo_agc_shader_header.h"
#include "evo_agc_pipes.h"
#include "evo_boot_log.h"
#include "evo_direct_mem.h"
#include "evo_dovi.h"
#include "evo_hdr_uv.h"
#include "evo_hw.h"
#include "evo_lsfg.h"
#include "evo_sdr_matrix.h"

#include <emmintrin.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>   /* access() for the diagnostic flag files */

/* PS5_tilemap, for de-swizzling the scanout in evo_agc_runtime_read_scanout().
 * Included here rather than linked: its only previous includer was main.c,
 * which is gone. */
#include "../../SDL_ps5tilemap.inc"

#define PS5_TILE_W_SHIFT 9    /* 1 << 9 == PS5_TILE_WIDTH  (512) */
#define PS5_TILE_H_SHIFT 7    /* 1 << 7 == PS5_TILE_HEIGHT (128) */
#define PS5_TILE_W_MASK  (PS5_TILE_WIDTH  - 1)
#define PS5_TILE_H_MASK  (PS5_TILE_HEIGHT - 1)
typedef char evo_tile_dims_must_be_pow2[
    ((1 << PS5_TILE_W_SHIFT) == PS5_TILE_WIDTH &&
     (1 << PS5_TILE_H_SHIFT) == PS5_TILE_HEIGHT) ? 1 : -1];

#define EVO_AGC_LOG_PREFIX "[evo_agc] "

#define EVO_AGC_DIRECT_MEM_TYPE 12  /* SCE_KERNEL_WB_ONION */
#define EVO_AGC_MAP_PROTECTION  0x33 /* PROT_CPU_RW | PROT_GPU_RW */

/*
 * The scanout surface is TILED - 128x128 pixel tiles of 0x10000 bytes each -
 * and its base address must be 2MB aligned. ps5-opengl states both as a
 * build-time contract (src/platform/ps5_scanout.h):
 *
 *   #define PS5_SCANOUT_ALIGNMENT 0x200000u
 *   #define PS5_SCANOUT_TILED_BYTES \
 *      (((W + 127)/128) * ((H + 127)/128) * 0x10000u)
 *   #if PS5_SCANOUT_BYTES < PS5_SCANOUT_TILED_BYTES || ...ALIGNMENT != 0
 *   #error Invalid tiled display buffer size or alignment
 *
 * This pool was allocated with 0x20000 (128KB), which put the buffers at
 * 0x2_7a7e0000 - 0x1e0000 past a 2MB boundary. The tiling hardware derives
 * every tile's address from an aligned base, so a misaligned one shuffles the
 * image into a regular repeating pattern: the "railway track" artifact chased
 * across this whole investigation. 1920x1080 needs 15*9*0x10000 = 0x870000
 * tiled bytes, well inside the 64MB per-buffer stride below.
 */
#define EVO_AGC_DIRECT_MEM_ALIGN UINT64_C(0x200000)

/*
 * The composite / stencil / depth budgets below are sized for the largest
 * render size this runtime will drive, not for 1080p: the panel is rendered
 * at its own resolution. Hardware reports full=3840x2160 on the dev console,
 * so 4K is the cap and the budgets are cut for it:
 *
 *   composite BGRA  align(3840*4,256) * 2160 = 33.2 MB  -> 40 MB
 *   depth D32F      3840*2160*4       = 33.2 MB          -> 40 MB
 *   stencil S8      3840*2160         =  8.3 MB          -> 16 MB
 *
 * each with room for the 64KB tiled padding. The 64 MB scanout stride already
 * had the headroom: 4K tiled needs ceil(3840/128)*ceil(2160/128)*0x10000 =
 * 30*17*0x10000 = 0x1FE0000, just under 32 MB.
 */
#define EVO_AGC_MAX_RENDER_W 3840
#define EVO_AGC_MAX_RENDER_H 2160

#define EVO_AGC_SCANOUT_STRIDE      UINT64_C(0x04000000) /* 64 MB per scanout buffer */
#define EVO_AGC_SCANOUT_TOTAL       UINT64_C(0x08000000) /* 128 MB for 2 buffers */
/* 128 MB = ~42.7 MB per frame slot (EVO_AGC_FRAME_SLOTS = 3). At 64 MB a slot
 * was 21.3 MB, and a software-decoded 4K 10-bit planar frame stages 16.6 MB of
 * Y plus 8.3 MB of interleaved RG16 chroma = 24.9 MB - so every such frame
 * failed "stage planar UV to RG16" and never reached the screen (#94, 4K AV1;
 * hardware 2026-09-25). 1080p frames and native NV12 never came near it. */
#define EVO_AGC_TRANSIENT_RING_SIZE UINT64_C(0x08000000) /* 128 MB transient ring */
#define EVO_AGC_COMMAND_BUFFER_SIZE UINT64_C(0x00600000) /* 6 MB (2 MB per slot * 3) */
#define EVO_AGC_SHADER_STORAGE_SIZE UINT64_C(0x00400000) /* 4 MB shader storage */
#define EVO_AGC_FENCE_STORAGE_SIZE  UINT64_C(0x00010000) /* 64 KB fence storage */
/* Persistent 1920x1080 BGRA staging texture for the OSD composite, plus its
 * quad. main.c rasterises the OSD into gl_scratch and hands it to
 * evo_gl_composite_bgra(); in --agc builds that used to be a no-op stub, so the
 * OSD simply never reached the panel during playback. */
#define EVO_AGC_COMPOSITE_SIZE      UINT64_C(0x02800000) /* 40 MB */
/* Stencil buffer for clip masks (border-radius clipping and masked
 * overlays; used by the old UI renderer (removed in #403; nothing calls this now)). S8 at 1920x1080 is ~2 MB raw; 8 MB covers the 64KB_Z_X tiled
 * padding with room to spare. Depth is left disabled - nothing here needs a
 * Z test, only stencil. */
#define EVO_AGC_STENCIL_SIZE        UINT64_C(0x01000000) /* 16 MB */
/* D32F at 1920x1080 is ~8 MB raw; 16 MB covers the tiled padding. The depth
 * TEST is never enabled - the surface exists because configuring DB with an
 * invalid Z format stopped the stencil planes working. */
#define EVO_AGC_DEPTH_SIZE          UINT64_C(0x02800000) /* 40 MB */
/* Full-canvas RGBA8 layer surfaces for backdrop-filter / filter composition.
 * Sized for the maximum render size (4K): pitch-aligned 256, standard pitch =
 * 4K*4 = 15360 bytes. Each layer is 32 MB, covering 4K RGBA8 (31.64 MB) with
 * margin. Layers use COMP_SWAP=STD (memory = R,G,B,A) so they can be sampled
 * back via the rgba8 T#; only the scanout uses COMP_SWAP=ALT for BGRA. */
#define EVO_AGC_LAYER_BYTES         UINT64_C(0x02000000) /* 32 MB per layer */
#define EVO_AGC_LAYER_TOTAL         (EVO_AGC_MAX_LAYERS * EVO_AGC_LAYER_BYTES)

#define EVO_AGC_TOTAL_DIRECT_MEM \
    (EVO_AGC_SCANOUT_TOTAL + EVO_AGC_TRANSIENT_RING_SIZE + \
     EVO_AGC_COMMAND_BUFFER_SIZE + EVO_AGC_SHADER_STORAGE_SIZE + \
     EVO_AGC_FENCE_STORAGE_SIZE + EVO_AGC_COMPOSITE_SIZE + \
     EVO_AGC_STENCIL_SIZE + EVO_AGC_DEPTH_SIZE + \
     EVO_AGC_LAYER_TOTAL)

/*
 * VideoOut buffer attribute. 0x...22000000 is the TILED BGRA attribute and
 * 0x...00000000 is the linear SDR one - EVO's own hardware-verified VideoOut
 * code had both as PP_VO_ATTR_TILED_BGRA / PP_VO_ATTR_SDR_LINEAR (deleted with
 * pp_videoout.c in GL-6, still in git at c588037^).
 *
 * This path MUST register LINEAR. Everything writing these buffers writes
 * linearly - the CPU backdrop clear, and the GPU colour target set up by
 * setup_color_target() - so registering them tiled makes the display walk the
 * same bytes in tile order, which paints a regular repeating block/stripe
 * pattern instead of the picture. It was registering tiled (this constant was
 * the tiled value under an "SDR" name), which is what the "railway track"
 * artifact was, and why even a pure-CPU linear test pattern never appeared.
 * #27 hit the same wall from the other side and recorded it: the sceAgc
 * present path needs the linear attribute, the CPU-tiler attribute comes out
 * R<->B swapped / garbled (hw 2026-09-04).
 */
#define EVO_AGC_VIDEO_FORMAT_SDR UINT64_C(0x8000000000000000)
/*
 * HDR10: Bgr10A2Bt2100Pq - 10:10:10:2, BT.2020 primaries, ST.2084 PQ
 * (third_party/SharpProspero VideoOutTypes.cs). Note the 0x22000000 bits are
 * the RGB-vs-BGR channel order, not tiling: Rgba8Srgb is 0x8000000022000000
 * and Bgra8Srgb 0x8000000000000000. EVO's scanout is BGR ordered (the GPU
 * writes it with COMP_SWAP=ALT), so HDR must be the BGR variant too - the
 * RGB one this used to hold would swap red and blue. Used by
 * evo_agc_runtime_set_hdr_output().
 */
#define EVO_AGC_VIDEO_FORMAT_HDR UINT64_C(0x8100070400000000)

/* Platform declarations */
int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end,
                                      size_t bytes, size_t alignment,
                                      int memory_type, int64_t *offset);
int32_t sceKernelMapDirectMemory(void **address, size_t bytes, int protection,
                                 int flags, int64_t offset, size_t alignment);
int32_t sceKernelReleaseDirectMemory(int64_t offset, size_t bytes);
int32_t sceKernelMunmap(void *address, size_t bytes);
int     sceKernelUsleep(unsigned int microseconds);

int32_t sceVideoOutOpen(int32_t user_id, int32_t bus_type, int32_t index, const void *param);
int32_t sceVideoOutClose(int32_t handle);
int32_t sceVideoOutSetFlipRate(int32_t handle, int32_t rate);
int32_t sceVideoOutConfigureOutput(int32_t handle, uint64_t mode,
                                   const void *options, const void *reserved0, uint64_t reserved1);
int32_t sceVideoOutIsOutputSupported(int32_t handle, uint64_t mode,
                                     const void *options, const void *reserved0, uint64_t reserved1);

/*
 * sceVideoOutConfigureOutput modes per evo_vo_rate. libSceVideoOut's parser
 * (0x188e0 in the 12.70 sprx) maps each to a refresh token: 2 -> 1 (23.976),
 * 3 -> 4 (24), 9 -> 2 (50), 0xF -> 13 (119.88). The Blu-ray player core uses
 * the same low bytes in its full 0xb/0xc0000040x modes and falls back
 * 24 -> 23.976 and 25 -> 50 when only the small modes are allowed.
 */
static const struct {
    uint64_t    mode;
    const char *name;
} k_vo_rates[EVO_VO_RATE_COUNT] = {
    [EVO_VO_RATE_DEFAULT] = { UINT64_C(0x1), "default" },
    [EVO_VO_RATE_23_976]  = { UINT64_C(0x2), "23.976 Hz" },
    [EVO_VO_RATE_24]      = { UINT64_C(0x3), "24 Hz" },
    [EVO_VO_RATE_50]      = { UINT64_C(0x9), "50 Hz" },
    [EVO_VO_RATE_119_88]  = { UINT64_C(0xF), "119.88 Hz" },
};

/* Output-mode readback. ABI verified in third_party/ps5-opengl
 * (ps5_agc_native_runtime.c: runtime_resolution_status_t). */
typedef struct evo_vo_resolution_status {
    uint32_t full_width, full_height, pane_width, pane_height;
    uint64_t refresh_rate;
    float    screen_inches;
    uint32_t reserved[4];
} evo_vo_resolution_status;
int32_t sceVideoOutGetResolutionStatus(int32_t handle, evo_vo_resolution_status *status);

/* Display output status & dynamic range (SDR/HDR) readback. ABI verified in third_party/SharpProspero. */
typedef struct evo_vo_output_status {
    uint32_t resolution;
    uint32_t dynamic_range; /* 0 unknown, 1 SDR, 2 HDR */
    uint64_t refresh_rate;
    uint64_t flags;        /* bit 0: HDR output active */
    uint64_t reserved[3];
} evo_vo_output_status;
int32_t sceVideoOutGetOutputStatus(int32_t handle, evo_vo_output_status *status);
void    sceVideoOutSetBufferAttribute2(void *attribute, uint64_t format, uint32_t tiling,
                                       uint32_t width, uint32_t height, uint64_t option,
                                       uint32_t reserved0, uint64_t reserved1);
int32_t sceVideoOutRegisterBuffers2(int32_t handle, int32_t set_index, int32_t start_index,
                                    void *buffers, int32_t count, void *attribute,
                                    int32_t option, void *reserved);
int32_t sceVideoOutUnregisterBuffers(int32_t handle, int32_t set_index);
int32_t sceVideoOutWaitVblank(int32_t handle);
/* CPU-side flip - what pp_videoout.c used (hardware-verified) rather than
 * relying solely on the GPU's sceAgcDcbSetFlip packet. */
int32_t sceVideoOutSubmitFlip(int32_t handle, int32_t buffer_index,
                              int32_t flip_mode, int64_t flip_arg);
int32_t sceVideoOutGetFlipStatus(int32_t handle, void *status);

typedef struct {
    void *data;
    void *metadata;
    void *reserved0;
    void *reserved1;
} evo_video_buffer_t;

typedef struct {
    uint8_t reserved[80];
} evo_video_attribute_t;

typedef struct evo_agc_device {
    int                     initialized;
    int                     width;
    int                     height;
    int                     is_hdr;          /* scanout registered HDR10 right now */
    int                     display_is_hdr;
    int                     last_video_trc;  /* -1 none yet, else the frame's color_trc */
    int                     display_dynamic_range;
    uint32_t                display_resolution_token;
    int                     supports_120hz;
    int                     is_120hz;
    int                     current_refresh_rate;
    evo_vo_rate             output_rate;       /* the mode EVO last configured */
    unsigned                rate_supported;    /* bit per evo_vo_rate, from IsOutputSupported */
    int                     is_player_mode;

    /* #114: the last output-mode change (120 Hz or HDR) that has not reached
     * the screen yet. Logged, with how long it took, at the first flip after
     * it; NULL once that flip has retired. */
    const char             *mode_switch_what;
    int64_t                 mode_switch_t0_us;
    int                     mode_switch_block_ms;

    /* Per-scanout-buffer: UI was composited into it, so it cannot be reused
     * without a clear even in player mode. See evo_agc_runtime_note_ui_drawn. */
    int                     ui_dirty[2];
    /* Per-scanout-buffer: the video PTS its quad currently holds, or
     * INT64_MIN if it holds no video. See evo_agc_runtime_video_slot_stale. */
    int64_t                 video_pts[2];
    /* Last staged copy of each video plane, so redrawing the same frame into
     * the other scanout buffer does not re-copy it. See stage_plane. */
    struct {
        const uint8_t *src;
        int            src_pitch;
        int            planar_rg16;
        const uint8_t *src2;
        int            src2_pitch;
        uint32_t       width, height, bpp;
        int64_t        pts_us;
        uint64_t       frame_staged;
        uint32_t       gpu_pitch;
        uint64_t       gpu_addr;
        int            valid;
    }                       stage_cache[3];

    int32_t                 video_handle;
    int                     active_backbuffer;
    uint32_t                current_slot;
    uint64_t                frame_counter;
    int64_t                 flip_arg;

    int64_t                 direct_mem_offset;
    uint8_t                *direct_mem_base;
    size_t                  direct_mem_bytes;

    uint8_t                *scanout_buffers[2];
    evo_agc_transient_ring_t transient_ring;

    uint32_t               *dcb_slots[EVO_AGC_FRAME_SLOTS];
    uint32_t                dcb_slot_capacity_dwords;
    SceAgcCommandBuffer     current_cb;

    /* The GPU writes a 32-bit marker here at end-of-pipe (RELEASE_MEM event
     * 40). A slot is retired when its fence reads back the marker that slot's
     * last submit asked for - "wait for it to become 0" cannot work, because
     * the value written is whatever we pass to the packet. */
    volatile uint32_t      *fences[EVO_AGC_FRAME_SLOTS];
    uint32_t                fence_expect[EVO_AGC_FRAME_SLOTS];
    uint32_t                fence_marker;
    /* The token each slot's transient-ring region was sealed with. Reopening a
     * sealed slot requires handing that exact token back once the GPU is proven
     * done with it. */
    uint64_t                ring_token[EVO_AGC_FRAME_SLOTS];

    struct evo_agc_gpu_regs *gpu_regs;
    evo_agc_pipeline_t      pipelines[EVO_AGC_PIPE_COUNT];
    int                     bound_pipeline;

    uint16_t               *quad_indices;
    uint8_t                *composite_pixels;   /* 256-aligned, pitched */
    uint32_t                composite_pitch;
    void                   *composite_quad;     /* 4 verts, ui_screen_2d vertex layout */
    uint8_t                *stencil_base;
    uint8_t                *depth_base;
    /* Layer surfaces (backdrop-filter / filter composition, for the old UI renderer (removed in #403; nothing calls this now)). Each is an
     * independent full-canvas RGBA8 target; `current_target` records which one
     * the DCB's MRT0 currently points at (NULL = scanout backbuffer), so
     * switching can skip redundant *RegistersIndirect packets. */
    evo_agc_layer_surface_t layers[EVO_AGC_MAX_LAYERS];
    const evo_agc_layer_surface_t *current_layer_target;
    /* Active scissor, mirrored from evo_agc_runtime_set_scissor. A pushed
     * layer is only required to be transparent-black inside it, so the
     * acquire clear uses this instead of wiping the whole canvas. */
    int scissor_x, scissor_y, scissor_w, scissor_h;
    /* Clip-mask state (the old UI renderer (removed in #403; nothing calls this now)). Rather than clearing the stencil buffer before
     * every Set (a multi-MB fill per mask), each Set claims the next unused
     * value and the test compares against it. The buffer is zeroed once per
     * frame, so an unwritten texel can never collide with a live mask. */
    uint32_t                stencil_ref;        /* value the test compares to */
    uint32_t                stencil_counter;    /* last value handed out */
    int                     stencil_func_equal; /* 0 = NOTEQUAL (SetInverse) */
    int                     clip_mask_enabled;
    uint32_t                clip_mask_calls;    /* RenderToClipMask this frame */
    uint32_t                clip_enable_calls;  /* EnableClipMask this frame   */
    int                     frame_active;
    /* Whether any draw was emitted into the current frame's DCB. */
    int                     frame_has_draws;
    /* Health counters. Content silently vanishing as a frame gets busier looks
     * like "a black area creeping across the screen while things load", so each
     * way a draw can be dropped is counted rather than ignored. */
    uint32_t                ring_alloc_fail;
    uint32_t                tex_alloc_fail;
    uint32_t                dcb_peak_dwords;
    /* Smallest DCB actually presented in the current reporting window. A frame
     * that clears the whole back buffer and then draws only a fraction of the
     * UI flips a mostly-black screen - which is what a "black flash" is. */
    uint32_t                dcb_min_presented;
    uint32_t                presents;
    uint32_t                flip_waits;
    uint32_t                flip_timeouts;

    /* sceAgcGetRegisterDefaults(), kept for colour targets built per frame
     * (the upscaler's scratch surfaces change size with the source). */
    void                   *agc_defaults;

    /* #103 upscaler. See agc_upscale_* below. */
    struct {
        int          requested;        /* EVO_AGC_UPSCALE_* from Settings */
        int          cap;              /* highest mode GPU time allows */
        int          downgrade_notice; /* -1, or the mode just capped to */
        int          net_pref;         /* EVO_AGC_UPNET_* from Settings */
        int          net_cap;          /* largest network GPU time allows: 0 S, 1 M, 2 UL */
        int          restore_req;      /* AI RESTORE from Settings */
        int          restore_cap;      /* 0 once GPU time dropped it for the session */
        int          restore_on;       /* the last plan ran it */
        const char  *label;            /* what the last frame used */
        /* Scratch surfaces, in two blocks of EVO_AGC_UP_SLOT_BYTES slots
         * allocated on first use: [0] the 5 every mode needs, [1] the 8 more
         * only Anime4K UL does. 0 = not yet, 1 = ok, -1 = failed for good. */
        int          alloc_state[2];
        int64_t      mem_offset[2];
        uint8_t     *mem_base[2];
        /* The last plan, so a change of source or mode is logged once. */
        int          last_key[7];
        /* The network's result still in the scratch slots: for which source
         * frame, plan and picture settings. A redraw of the same frame (the
         * other scanout buffer, a subtitle or OSD frame over it) then runs
         * only the final pass. See agc_upscale_run. */
        int                  net_valid;
        int64_t              net_pts;
        evo_agc_up_net_key_t net_key;
        uint32_t             reused;   /* final-pass-only runs, for the us= log */
        /* This frame carried upscale passes; frame_end times its GPU work. */
        int          this_frame;
        uint32_t     window_frames;
        uint64_t     window_us;
        uint32_t     over_budget_windows;
        /* #123 pass barrier: a release that writes `bar_value` to `bar_label`
         * at end-of-pipe, then a WAIT_REG_MEM on it, so the next pass cannot
         * read a surface before the previous pass has finished writing it.
         * bar_state: 0 not probed, 1 probe ok, -1 probe failed (old barrier). */
        volatile uint32_t *bar_label;
        uint32_t     bar_value;
        int          bar_state;
        int          strong_bar;       /* the chain being recorded wants it */
    } up;

    /* #105 frame interpolation (motion smoothing). See agc_motion_smoothing_* below. */
    struct {
        int          requested;        /* EVO_AGC_MOTION_SMOOTH_* from Settings */
        int          cap;              /* highest mode GPU time allows (HIGH -> LOW -> OFF) */
        int          downgrade_notice; /* -1, or the mode just capped to */
        float        phase;            /* phase t in [0.0, 1.0] from presentation clock */
        double       source_fps;       /* input video fps */
        const char  *label;            /* what the last frame used */
        int          active_plan;      /* 1 if motion smoothing is running */
        int          resident_slot_a;  /* slot index for Frame A (default UP_SLOT_INTERP_A = 5) */
        int          resident_slot_b;  /* slot index for Frame B (default UP_SLOT_INTERP_B = 6) */
        int64_t      pts_a;            /* PTS of resident Frame A */
        int64_t      pts_b;            /* PTS of resident Frame B */
        int          have_a;
        int          have_b;
        int          me_done;          /* ME + median run for current pair */
        uint32_t     mv_w;             /* width of motion vector grid */
        uint32_t     mv_h;             /* height of motion vector grid */
        int          last_key[5];
        int          this_frame;       /* Frame carried interp passes */
        uint32_t     window_frames;
        uint64_t     window_us;
        uint32_t     over_budget_windows;
    } interp;
} evo_agc_device_t;

typedef struct evo_agc_gpu_regs {
    SceAgcRegister color_targets[2][16];
    SceAgcRegister layer_targets[EVO_AGC_MAX_LAYERS][16];
    SceAgcRegister depth_target[16];
    struct {
        SceAgcRegister cx_regs[128];
        SceAgcRegister sh_regs[32];
        SceAgcRegister uc_regs[8];
    } pipes[EVO_AGC_PIPE_COUNT];
} evo_agc_gpu_regs_t;

static evo_agc_device_t g_agc_dev = {0};

/* #103 upscaler, defined beside evo_agc_blit_yuv. */
static void agc_upscale_release(void);
static void agc_upscale_note_gpu_time(uint64_t us);
/* #105 frame interpolation, defined beside evo_agc_blit_yuv. */
static void agc_interp_note_gpu_time(uint64_t us);

/*
 * Present path: no GPU SetFlip in the DCB; the CPU calls sceVideoOutSubmitFlip
 * once the frame's end-of-pipe fence retires.
 *
 * This was picked over the GPU-side flip because it is the one that is actually
 * proven on hardware here, and because the fence it waits on is what turned a
 * blank screen into a per-frame yes/no signal: a DCB with no draws retired in
 * ~0ms while the first DCB containing draws never retired at all, which is what
 * localised the GPU wedge to the draw. Revisit the in-DCB flip once the picture
 * is correct; it saves a CPU round trip per frame.
 */

/*
 * Read back what is ACTUALLY in the scanout after a frame, instead of reasoning
 * about registers. Logs a coarse luminance thumbnail plus how many pixels
 * differ from the backdrop clear. This is what turned "blank screen" into a
 * fact: changed=0 proved no fragment was reaching the colour target at all,
 * which killed the tiling theory and localised the bug to the draw.
 *
 *   all blank, changed==0  -> draws are not reaching the colour target
 *   recognisable layout    -> GPU drew correctly; the panel is descrambling it
 *   changed>0, no structure-> GPU wrote, but to the wrong addresses
 *
 * Runs once, on memory the GPU has already fenced as complete.
 */
static void agc_dump_scanout(const uint32_t *buf, int w, int h)
{
    static const char ramp[] = " .:-=+*#%@";
    const uint32_t backdrop = 0xff100d0du;
    size_t changed = 0;

    for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; ++i)
        if (buf[i] != backdrop)
            ++changed;

    evo_boot_log("agc scanout dump %dx%d changed=%zu (%.2f%%) px0=%08x px_mid=%08x",
                 w, h, changed, 100.0 * (double)changed / ((double)w * (double)h),
                 buf[0], buf[((size_t)h / 2) * (size_t)w + (size_t)w / 2]);

    /*
     * The most common non-backdrop colours actually sitting in the scanout.
     * Compare these against the RCSS palette (#38bdf8 sky blue, #2a3b55 navy,
     * #121b2e near-black navy): if the buffer holds 0x..38bdf8 the GPU wrote
     * the right bytes and the DISPLAY is reordering them; if it holds
     * 0x..f8bd38 the swap happened before the scanout. Guessing channel order
     * from screenshots has cost two builds - this settles which side it is on.
     */
    struct { uint32_t colour; uint32_t count; } top[6] = {{0, 0}};
    for (size_t i = 0; i < (size_t)w * (size_t)h; i += 16) {
        const uint32_t c = buf[i];
        if (c == backdrop)
            continue;
        int slot = -1;
        for (int k = 0; k < 6; ++k) {
            if (top[k].count && top[k].colour == c) { slot = k; break; }
            if (!top[k].count && slot < 0) slot = k;
        }
        if (slot < 0) continue;
        top[slot].colour = c;
        top[slot].count++;
    }
    for (int k = 0; k < 6; ++k)
        if (top[k].count)
            evo_boot_log("agc scanout top[%d] %08x n=%u", k, top[k].colour,
                         top[k].count);

    for (int cy = 0; cy < 18; ++cy) {
        char row[40];
        for (int cx = 0; cx < 32; ++cx) {
            const int x = (cx * w) / 32 + w / 64;
            const int y = (cy * h) / 18 + h / 36;
            const uint32_t p = buf[(size_t)y * (size_t)w + (size_t)x];
            const unsigned lum = (((p >> 16) & 0xff) * 77u +
                                  ((p >> 8) & 0xff) * 151u +
                                  (p & 0xff) * 28u) >> 8;
            row[cx] = ramp[(lum * 9u) / 255u];
        }
        row[32] = 0;
        evo_boot_log("agc scan[%02d] |%s|", cy, row);
    }
}

void evo_agc_runtime_cache_flush(const void *address, size_t bytes)
{
    if (!address || !bytes)
        return;
    /* Walk whole 64B cache lines: round the start down and the end up so a
     * range that doesn't happen to start/end on a line boundary still gets
     * every line it touches evicted. */
    const uint8_t *at  = (const uint8_t *)((uintptr_t)address & ~(uintptr_t)63);
    const uint8_t *end = (const uint8_t *)address + bytes;
    for (; at < end; at += 64)
        __asm__ volatile("clflush (%0)" : : "r"(at) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

/*
 * Non-temporal fill/copy for the GPU-visible direct-memory buffers.
 *
 * Everything the CPU writes for the GPU - the backdrop clear, the staged video
 * planes, the OSD composite texture - lands in write-back memory that the
 * display controller and the command processor read straight from DRAM, so
 * every write used to be chased by evo_agc_runtime_cache_flush() walking the
 * range one 64-byte clflush at a time. At 1080p the backdrop clear alone is
 * 8.3 MB of stores plus ~130,000 clflushes, every frame the menu is up.
 *
 * movntdq writes through the write-combining buffers without allocating a
 * cache line, so the range needs no flush at all and one sfence orders the
 * whole batch. Every buffer these run on comes out of the 256-byte-aligned
 * direct-memory arena; the fallback covers a range that is not 16-byte
 * aligned or sized and keeps the old memcpy + clflush behaviour.
 *
 * Touch /mnt/usb0/evo_agc_no_nt to put every caller back on memcpy + clflush
 * without a rebuild, should a future firmware disagree about non-temporal
 * stores into the scanout pool.
 */
static int nt_stores_enabled(void)
{
    static int s_state = -1;
    if (s_state < 0)
        s_state = (access("/mnt/usb0/evo_agc_no_nt", F_OK) == 0) ? 0 : 1;
    return s_state;
}

void evo_agc_runtime_stream_fill(void *dst, uint32_t value32, size_t bytes)
{
    uint8_t *d = (uint8_t *)dst;
    if (!d || !bytes)
        return;
    if (!nt_stores_enabled() || ((uintptr_t)d & 15u) || (bytes & 15u)) {
        uint32_t *p = (uint32_t *)dst;
        size_t words = bytes / 4u;
        for (size_t i = 0; i < words; ++i)
            p[i] = value32;
        if (bytes & 3u)
            memset(d + words * 4u, (int)(value32 & 0xffu), bytes & 3u);
        evo_agc_runtime_cache_flush(dst, bytes);
        return;
    }
    const __m128i v = _mm_set1_epi32((int)value32);
    const size_t n = bytes / 16u;
    for (size_t i = 0; i < n; ++i)
        _mm_stream_si128(((__m128i *)d) + i, v);
    _mm_sfence();
}

/*
 * Bytes a scanout buffer actually occupies. The scanout is TILED in
 * PS5_TILE_WIDTH x PS5_TILE_HEIGHT (512x128) blocks, so a height that is not a
 * multiple of 128 - 2160 and 1080 both - is padded to a whole tile row, and the
 * surface is ceil(h/128)*128 rows of `width` long, not width*height.
 *
 * The backdrop clears used width*height*4, which stops 245,760 bytes short at
 * 4K. In the tile layout that tail is the bottom-right corner (the right end
 * of the last, partial tile row), so it was never cleared: the menu's
 * background stayed there as a dark rectangle in the letterbox bar through
 * every film, because the video quad does not cover the bars. The allocation
 * is EVO_AGC_SCANOUT_STRIDE (64 MB), far above the 33.4 MB this returns.
 */
static size_t scanout_tiled_bytes(void)
{
    const size_t rows = ((size_t)g_agc_dev.height + PS5_TILE_HEIGHT - 1) &
                        ~(size_t)(PS5_TILE_HEIGHT - 1);
    size_t bytes = rows * (size_t)g_agc_dev.width * 4u;
    if (bytes > (size_t)EVO_AGC_SCANOUT_STRIDE)
        bytes = (size_t)EVO_AGC_SCANOUT_STRIDE;
    return bytes;
}

/*
 * Copy `height` rows of `row_bytes` from a src pitch to a dst pitch. The dst
 * rows start 16-byte aligned (every staging pitch here is 256-byte aligned),
 * so only the ragged tail of a row whose width is not a multiple of 16 falls
 * back - and only that tail is flushed.
 */
static void stream_copy_rows(uint8_t *dst, size_t dst_pitch,
                             const uint8_t *src, size_t src_pitch,
                             size_t row_bytes, uint32_t height)
{
    if (!dst || !src || !row_bytes || !height)
        return;

    if (!nt_stores_enabled() || ((uintptr_t)dst & 15u) || (dst_pitch & 15u)) {
        for (uint32_t r = 0; r < height; ++r)
            memcpy(dst + (size_t)r * dst_pitch, src + (size_t)r * src_pitch,
                   row_bytes);
        evo_agc_runtime_cache_flush(dst,
                                    dst_pitch * (size_t)(height - 1u) + row_bytes);
        return;
    }

    const size_t bulk = row_bytes & ~(size_t)15;
    const size_t tail = row_bytes - bulk;
    const size_t n = bulk / 16u;

    for (uint32_t r = 0; r < height; ++r) {
        uint8_t *d = dst + (size_t)r * dst_pitch;
        const uint8_t *sp = src + (size_t)r * src_pitch;
        if (((uintptr_t)sp & 15u) == 0u) {
            for (size_t i = 0; i < n; ++i)
                _mm_stream_si128(((__m128i *)d) + i,
                                 _mm_load_si128(((const __m128i *)sp) + i));
        } else {
            for (size_t i = 0; i < n; ++i)
                _mm_stream_si128(((__m128i *)d) + i,
                                 _mm_loadu_si128(((const __m128i *)sp) + i));
        }
        if (tail) {
            memcpy(d + bulk, sp + bulk, tail);
            evo_agc_runtime_cache_flush(d + bulk, tail);
        }
    }
    _mm_sfence();
}

static SceAgcRegister *alloc_transient_cx(uint32_t count)
{
    evo_agc_transient_slice_t slice;
    if (evo_agc_transient_ring_alloc(&g_agc_dev.transient_ring,
                                     g_agc_dev.current_slot,
                                     count * sizeof(SceAgcRegister),
                                     16, &slice) != EVO_AGC_TRANSIENT_OK)
        return NULL;
    return (SceAgcRegister *)slice.cpu;
}

/* -------------------------------------------------------------------------
 * Pipeline construction
 *
 * The opengnm-psbc "package" path that used to live here - an ELF carrying
 * .shader_header / .shader_text, parsed by extract_shader_sections() and
 * validate_shader_header() - is gone along with the hand-written build wrapper
 * that produced it. Shaders now come from tools/build_agc_pipes.py: amdllpc
 * compiles a .pipe whose [ResourceMapping] declares the user-data layout next
 * to the shader source, and every AGC register is DERIVED from the PAL metadata
 * in the resulting ELF rather than chosen by a wrapper's command line.
 *
 * That wrapper shipped two silent, hardware-only defects this replaces:
 * VGT_ESGS_RING_ITEMSIZE packaged as 4 instead of 1 (which wedged the GPU on
 * the first DCB containing a real draw), and a vertex stage compiled with no
 * descriptor binding for its own uniform block (which drew zero fragments while
 * faulting nothing). Neither is expressible in the .pipe form.
 * ------------------------------------------------------------------------- */

static int compile_agc_pipeline(evo_agc_pipeline_t *pipe, uint8_t *storage_base,
                                size_t *storage_used,
                                const evo_agc_shader_metadata_t *meta,
                                const char *name)
{
    pipe->vs_shader = NULL;
    pipe->ps_shader = NULL;
    pipe->cx_reg_count = 0;
    pipe->sh_reg_count = 0;
    pipe->uc_reg_count = 0;
    pipe->draw_modifier = 0;
    pipe->valid = 0;

    if (!meta || !meta->gs_isa || !meta->ps_isa)
        return -1;

    const uint32_t gs_bytes = meta->gs_isa_bytes + EVO_AGC_SHADER_FOOTER_BYTES;
    const uint32_t ps_bytes = meta->ps_isa_bytes + EVO_AGC_SHADER_FOOTER_BYTES;

    /* Everything below lives in direct memory the GPU reads; the whole region
     * is cache-flushed once at the end of evo_agc_runtime_init(). */
    size_t at = (*storage_used + 0x3fffu) & ~(size_t)0x3fff;
    evo_agc_shader_arena_t *gs_arena = (evo_agc_shader_arena_t *)(storage_base + at);
    at = (at + sizeof(*gs_arena) + 0xffu) & ~(size_t)0xff;
    evo_agc_shader_arena_t *ps_arena = (evo_agc_shader_arena_t *)(storage_base + at);
    at = (at + sizeof(*ps_arena) + 0xffu) & ~(size_t)0xff;

    uint8_t *gs_code = storage_base + at;
    at = (at + gs_bytes + 0xffu) & ~(size_t)0xff;
    uint8_t *ps_code = storage_base + at;
    at = (at + ps_bytes + 0xffu) & ~(size_t)0xff;

    uint8_t *linked_cx = storage_base + at;
    at = (at + 0x1000u + 0xffu) & ~(size_t)0xff;
    uint8_t *linked_uc = storage_base + at;
    at = (at + 0x1000u + 0xffu) & ~(size_t)0xff;
    *storage_used = at;

    if (evo_agc_shader_header_build(gs_arena, EVO_AGC_SHADER_PRE_RASTER,
                                    gs_bytes, meta) != 0 ||
        evo_agc_shader_header_build(ps_arena, EVO_AGC_SHADER_PIXEL,
                                    ps_bytes, meta) != 0) {
        evo_boot_log("agc pipe %s: header build failed", name);
        return -2;
    }
    evo_agc_shader_write_code(gs_code, meta->gs_isa, meta->gs_isa_bytes);
    evo_agc_shader_write_code(ps_code, meta->ps_isa, meta->ps_isa_bytes);

    /* sceAgcCreateShader resolves the arena's self-relative pointer fields in
     * place and hands the arena back as the object, so a returned pointer that
     * is not the arena means the header was rejected. */
    int ret = sceAgcCreateShader(&pipe->vs_shader, gs_arena, gs_code);
    if (ret != 0 || pipe->vs_shader != gs_arena) {
        evo_boot_log("agc pipe %s: CreateShader(GS) rc=%d obj=%p arena=%p",
                     name, ret, pipe->vs_shader, (void *)gs_arena);
        return -3;
    }
    ret = sceAgcCreateShader(&pipe->ps_shader, ps_arena, ps_code);
    if (ret != 0 || pipe->ps_shader != ps_arena) {
        evo_boot_log("agc pipe %s: CreateShader(PS) rc=%d obj=%p arena=%p",
                     name, ret, pipe->ps_shader, (void *)ps_arena);
        return -4;
    }

    /* 4 = triangle list. */
    ret = sceAgcLinkShaders(linked_cx, linked_uc, NULL,
                            pipe->vs_shader, pipe->ps_shader, 4);
    if (ret != 0) {
        evo_boot_log("agc pipe %s: LinkShaders rc=%d", name, ret);
        return -5;
    }

    /* Register plan order matches ps5-opengl's append_shader_state and
     * ps5-xash3d's ps5_pipeline_build: the linker's 34 context registers, then
     * the pre-raster stage's 10, then the pixel stage's 9. Read straight out of
     * our own arenas rather than chasing pointers inside the shader object. */
    uint32_t cx_total = 0;
    memcpy(pipe->cx_regs, linked_cx, 34u * sizeof(SceAgcRegister));
    cx_total = 34u;
    memcpy(pipe->cx_regs + cx_total, gs_arena->cx,
           meta->pre_raster_cx_count * sizeof(SceAgcRegister));
    cx_total += meta->pre_raster_cx_count;
    memcpy(pipe->cx_regs + cx_total, ps_arena->cx,
           meta->pixel_cx_count * sizeof(SceAgcRegister));
    cx_total += meta->pixel_cx_count;
    /* SPI_PS_INPUT_CNTL_0..N - the parameter slot and flat/interpolated mode
     * for each pixel-stage input. These cannot go in the arena (its CX array
     * is a fixed 9 for the pixel stage), so they are appended here. */
    if (meta->ps_input_cntl && meta->ps_input_cntl_count &&
        cx_total + meta->ps_input_cntl_count <= 128u) {
        memcpy(pipe->cx_regs + cx_total, meta->ps_input_cntl,
               meta->ps_input_cntl_count * sizeof(SceAgcRegister));
        cx_total += meta->ps_input_cntl_count;
    }
    pipe->cx_reg_count = cx_total;

    memcpy(pipe->sh_regs, gs_arena->sh, 6u * sizeof(SceAgcRegister));
    memcpy(pipe->sh_regs + 6, ps_arena->sh, 6u * sizeof(SceAgcRegister));
    pipe->sh_reg_count = 12u;

    memcpy(pipe->uc_regs, linked_uc, 3u * sizeof(SceAgcRegister));
    pipe->uc_reg_count = 3u;

    pipe->draw_modifier = meta->draw_modifier;
    pipe->user_data = (evo_agc_user_data_layout_t){
        .vs_count = meta->vs_user_sgpr_count,
        .ps_count = meta->ps_user_sgpr_count,
        .vs_const_table_dword = meta->vs_const_table_dword,
        .vs_vertex_table_dword = meta->vs_vertex_table_dword,
        .ps_const_table_dword = meta->ps_const_table_dword,
        .ps_texture_table_dword = meta->ps_texture_table_dword,
    };
    pipe->valid = 1;

    /* The VS-out/PS-in linkage, logged the way ps5-opengl logs it under
     * PSBC_DEBUG_IO. gs_pgm/ps_pgm must be non-zero: those are the shader entry
     * addresses sceAgcCreateShader filled in. */
    evo_boot_log("agc pipe %s cx=%u sh=%u uc=%u modifier=%#llx "
                 "gs_pgm=%08x:%08x ps_pgm=%08x:%08x",
                 name, pipe->cx_reg_count, pipe->sh_reg_count,
                 pipe->uc_reg_count, (unsigned long long)pipe->draw_modifier,
                 gs_arena->sh[4].value, gs_arena->sh[5].value,
                 ps_arena->sh[2].value, ps_arena->sh[3].value);
    evo_boot_log("agc pipe %s user_data vs_n=%u ps_n=%u const=%d vtx=%d ps_const=%d tex=%d",
                 name, meta->vs_user_sgpr_count, meta->ps_user_sgpr_count,
                 meta->vs_const_table_dword, meta->vs_vertex_table_dword,
                 meta->ps_const_table_dword, meta->ps_texture_table_dword);
    return 0;
}

/* -------------------------------------------------------------------------
 * #376 Compute dispatch
 *
 * A compute pipeline is its machine code plus the COMPUTE_* SH registers
 * build_agc_pipes.py derived from PAL metadata. Nothing goes through
 * sceAgcCreateShader: the registers are written with SET_SH_REG and the work
 * is started with DISPATCH_DIRECT, both into the ordinary graphics DCB.
 * ------------------------------------------------------------------------- */

typedef struct agc_compute_pipe {
    const evo_agc_compute_metadata_t *meta;
    uint64_t code_addr;
    int      valid;
} agc_compute_pipe_t;

static agc_compute_pipe_t g_agc_cs_canary;

static size_t agc_compute_place(agc_compute_pipe_t *pipe,
                                const evo_agc_compute_metadata_t *meta,
                                uint8_t *storage_base, size_t used, const char *name)
{
    pipe->valid = 0;
    if (!meta || !meta->cs_isa || !meta->cs_isa_bytes || meta->user_sgpr_count > 16u)
        return used;
    size_t at = (used + 0xffu) & ~(size_t)0xff;
    memcpy(storage_base + at, meta->cs_isa, meta->cs_isa_bytes);
    /* s_code_end padding after the program, as amdllpc leaves it: the
     * instruction prefetcher may read past s_endpgm. */
    const uint32_t code_end = 0xbf9f0000u;
    for (uint32_t i = 0; i < 64u; ++i)
        memcpy(storage_base + at + meta->cs_isa_bytes + 4u * i, &code_end, 4);
    pipe->meta = meta;
    pipe->code_addr = (uint64_t)(uintptr_t)(storage_base + at);
    pipe->valid = 1;
    evo_boot_log("agc cs %s code=%#llx bytes=%u rsrc1=%08x rsrc2=%08x threads=%ux%ux%u "
                 "user=%u wave%u lds=%u",
                 name, (unsigned long long)pipe->code_addr, meta->cs_isa_bytes,
                 meta->rsrc1, meta->rsrc2, meta->num_thread[0], meta->num_thread[1],
                 meta->num_thread[2], meta->user_sgpr_count, meta->wave32 ? 32u : 64u,
                 meta->lds_bytes);
    return at + meta->cs_isa_bytes + 256u;
}

/* 1 = also program COMPUTE_STATIC_THREAD_MGMT_SE0..3 = all CUs on (what Mesa
 * does at queue init). Off by default: the driver owns that state. */
static int g_agc_cs_cu_masks;

/* `tables[k]` = GPU address of the descriptor table for [ResourceMapping]
 * node k (low 32 bits are written; see evo_agc_compute_metadata_t). */
static int agc_dispatch(const agc_compute_pipe_t *pipe, const uint64_t *tables,
                        uint32_t n_tables, uint32_t gx, uint32_t gy, uint32_t gz)
{
    if (!pipe || !pipe->valid || !g_agc_dev.frame_active)
        return -1;
    const evo_agc_compute_metadata_t *m = pipe->meta;
    SceAgcCommandBuffer *cb = &g_agc_dev.current_cb;

    uint32_t user[16] = {0};
    for (uint32_t k = 0; k < 8u; ++k) {
        const int32_t slot = m->node_dword[k];
        if (slot < 0)
            continue;
        if (k >= n_tables || !tables[k] || (uint32_t)slot >= m->user_sgpr_count)
            return -1;   /* the shader would read through an unset pointer */
        user[slot] = (uint32_t)tables[k];
    }

    const uint32_t start_and_threads[6] = {
        0u, 0u, 0u, m->num_thread[0], m->num_thread[1], m->num_thread[2],
    };
    const uint32_t pgm[2] = {
        (uint32_t)(pipe->code_addr >> 8), (uint32_t)(pipe->code_addr >> 40) & 0xffu,
    };
    const uint32_t rsrc[2] = { m->rsrc1, m->rsrc2 };
    const uint32_t zero = 0u;
    sceAgcCbSetShRegisterRangeDirect(cb, 0x204, start_and_threads, 6); /* START_X..NUM_THREAD_Z */
    sceAgcCbSetShRegisterRangeDirect(cb, 0x20c, pgm, 2);               /* PGM_LO/HI */
    sceAgcCbSetShRegisterRangeDirect(cb, 0x212, rsrc, 2);              /* PGM_RSRC1/2 */
    sceAgcCbSetShRegisterRangeDirect(cb, 0x215, &zero, 1);             /* RESOURCE_LIMITS */
    sceAgcCbSetShRegisterRangeDirect(cb, 0x218, &zero, 1);             /* TMPRING_SIZE: no scratch */
    sceAgcCbSetShRegisterRangeDirect(cb, 0x228, &m->rsrc3, 1);         /* PGM_RSRC3 */
    if (g_agc_cs_cu_masks) {
        const uint32_t all[2] = { 0xffffffffu, 0xffffffffu };
        sceAgcCbSetShRegisterRangeDirect(cb, 0x216, all, 2);           /* SE0, SE1 */
        sceAgcCbSetShRegisterRangeDirect(cb, 0x219, all, 2);           /* SE2, SE3 */
    }
    if (m->user_sgpr_count)
        sceAgcCbSetShRegisterRangeDirect(cb, 0x240, user, m->user_sgpr_count);
    return evo_agc_writer_dispatch(cb, gx, gy, gz, (int)m->wave32);
}

/* Compute canary, armed by /mnt/usb0/evo_cs_canary (a line "masks" in it also
 * programs the CU masks). Once, on a frame that is submitted anyway: 16
 * groups x 64 threads write (i * 2654435761) ^ seed into a 4 KB buffer, and
 * the CPU checks every word after the frame's fence. */
enum { CS_CANARY_WORDS = 1024u, CS_CANARY_SEED = 0x5eed0376u };
static int       g_cs_canary_state = -1;  /* -1 unread, 0 off, 1 armed, 2 in flight, 3 done */
static uint32_t *g_cs_canary_out;
static int64_t   g_cs_canary_t0_us;

static void agc_cs_canary_emit(void)
{
    if (g_cs_canary_state < 0) {
        FILE *f = fopen("/mnt/usb0/evo_cs_canary", "r");
        g_cs_canary_state = f != NULL;
        if (f) {
            char line[32] = {0};
            if (fgets(line, sizeof(line), f) && strncmp(line, "masks", 5) == 0)
                g_agc_cs_cu_masks = 1;
            fclose(f);
            evo_boot_log("agc cs canary armed (cu_masks=%d, valid=%d)",
                         g_agc_cs_cu_masks, g_agc_cs_canary.valid);
        }
    }
    if (g_cs_canary_state != 1 || !g_agc_cs_canary.valid)
        return;

    evo_agc_transient_ring_t *ring = &g_agc_dev.transient_ring;
    const uint32_t slot = g_agc_dev.current_slot;
    evo_agc_transient_slice_t cons, out, table;
    if (evo_agc_transient_ring_alloc(ring, slot, 16, 256, &cons) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, CS_CANARY_WORDS * 4u, 256, &out) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, 32, 256, &table) != EVO_AGC_TRANSIENT_OK) {
        evo_boot_log("agc cs canary: transient alloc failed, retrying next frame");
        return;
    }
    const uint32_t consts[4] = { CS_CANARY_SEED, CS_CANARY_WORDS, 0u, 0u };
    memcpy(cons.cpu, consts, sizeof(consts));
    memset(out.cpu, 0xee, CS_CANARY_WORDS * 4u);
    uint32_t *t = (uint32_t *)table.cpu;
    evo_agc_build_constant_vsharp(t, cons.gpu_addr, 16);                    /* binding 0 */
    evo_agc_build_constant_vsharp(t + 4, out.gpu_addr, CS_CANARY_WORDS * 4u); /* binding 1 */

    const uint64_t tables[1] = { table.gpu_addr };
    if (agc_dispatch(&g_agc_cs_canary, tables, 1, CS_CANARY_WORDS / 64u, 1, 1) != 0 ||
        evo_agc_writer_cs_partial_flush(&g_agc_dev.current_cb) != 0) {
        evo_boot_log("agc cs canary: dispatch not written");
        g_cs_canary_state = 3;
        return;
    }
    g_cs_canary_out = (uint32_t *)out.cpu;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_cs_canary_t0_us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    g_cs_canary_state = 2;
    evo_boot_log("agc cs canary: dispatched 16x64 code=%#llx table=%#llx out=%#llx",
                 (unsigned long long)g_agc_cs_canary.code_addr,
                 (unsigned long long)table.gpu_addr, (unsigned long long)out.gpu_addr);
}

/* After the frame's fence retired (`retired` = 0 if it timed out). */
static void agc_cs_canary_check(int retired)
{
    if (g_cs_canary_state != 2)
        return;
    g_cs_canary_state = 3;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000 - g_cs_canary_t0_us;
    evo_agc_runtime_cache_flush(g_cs_canary_out, CS_CANARY_WORDS * 4u);
    uint32_t good = 0, first_bad = UINT32_MAX;
    for (uint32_t i = 0; i < CS_CANARY_WORDS; ++i) {
        if (g_cs_canary_out[i] == ((i * 2654435761u) ^ CS_CANARY_SEED))
            good++;
        else if (first_bad == UINT32_MAX)
            first_bad = i;
    }
    if (good == CS_CANARY_WORDS) {
        evo_boot_log("agc cs canary: OK %u/%u words, frame retired in %lld us",
                     good, CS_CANARY_WORDS, (long long)us);
    } else {
        const uint32_t b = first_bad == UINT32_MAX ? 0u : first_bad;
        evo_boot_log("agc cs canary: FAIL %u/%u good, retired=%d after %lld us; "
                     "first bad [%u]=%08x want %08x; [0..3]=%08x %08x %08x %08x",
                     good, CS_CANARY_WORDS, retired, (long long)us, b, g_cs_canary_out[b],
                     (b * 2654435761u) ^ CS_CANARY_SEED, g_cs_canary_out[0],
                     g_cs_canary_out[1], g_cs_canary_out[2], g_cs_canary_out[3]);
    }
}

/* -------------------------------------------------------------------------
 * #376 compute helpers shared by the image canary and the LSFG backend
 * ------------------------------------------------------------------------- */

/* A GPU+CPU direct-memory block of its own (the LSFG images live in one). */
static uint8_t *agc_alloc_block(size_t bytes, int64_t *off_out)
{
    int64_t off = -1;
    void *va = NULL;
    int rc = sceKernelAllocateDirectMemory(0, (off_t)16 * 1024 * 1024 * 1024ULL, bytes,
                                           EVO_AGC_DIRECT_MEM_ALIGN,
                                           EVO_AGC_DIRECT_MEM_TYPE, &off);
    if (rc == 0 && off >= 0) {
        rc = sceKernelMapDirectMemory(&va, bytes, EVO_AGC_MAP_PROTECTION, 0, off,
                                      EVO_AGC_DIRECT_MEM_ALIGN);
        if (rc != 0 || !va) {
            sceKernelReleaseDirectMemory(off, bytes);
            va = NULL;
        }
    }
    if (off_out)
        *off_out = va ? off : -1;
    if (!va)
        evo_boot_log("agc cs: block alloc of %zu MB failed rc=%#x", bytes >> 20, (unsigned)rc);
    return (uint8_t *)va;
}

/* Compute -> anything barrier: every wave done (CS_PARTIAL_FLUSH), caches
 * flushed and invalidated by an end-of-pipe release that writes a label, and
 * the command processor held until that label lands. The #123 upscaler's
 * strong barrier, on a label of its own. */
static volatile uint32_t *g_cs_label;
static uint32_t g_cs_label_value;
static int g_cs_label_ok;   /* 0 unprobed, 1 probe passed, -1 failed */

/* #376 GPU timestamps around the LSFG work of one frame: [slot][0]=start,
 * [slot][1]=end, 64-bit GPU clock counter written at end of pipe. */
static volatile uint64_t *g_cs_ts;        /* 3 frame slots x 2 */
static uint32_t g_cs_ts_armed;            /* flip_arg of the frame that has a start */
static int      g_cs_ts_pending[3];

static int agc_cs_timestamp(int which)
{
    if (!g_cs_ts)
        return -1;
    const uint32_t slot = g_agc_dev.current_slot;
    volatile uint64_t *dst = &g_cs_ts[slot * 2u + (uint32_t)which];
    /* action 40 = CACHE_FLUSH_AND_INV_TS, no GCR, data select 3 = GPU clock. */
    return sceAgcCbReleaseMem(&g_agc_dev.current_cb, 40, 0, 0, 0, (void *)(uintptr_t)dst,
                              3, 0, 0, 0, 0, 0) ? 0 : -1;
}

static int agc_cs_barrier(void)
{
    SceAgcCommandBuffer *cb = &g_agc_dev.current_cb;
    if (g_cs_label_ok == 0 && g_cs_label)
        g_cs_label_ok = evo_agc_writer_wait_probe((uint64_t)(uintptr_t)g_cs_label) ? 1 : -1;
    if (g_cs_label_ok <= 0)
        return -1;
    if (++g_cs_label_value == 0u)
        g_cs_label_value = 1u;
    const uint64_t label = (uint64_t)(uintptr_t)g_cs_label;
    if (evo_agc_writer_cs_partial_flush(cb) != 0 ||
        evo_agc_writer_release_mem(cb, label, g_cs_label_value) != 0 ||
        evo_agc_writer_wait_label(cb, label, g_cs_label_value) != 0)
        return -1;
    return 0;
}

static agc_compute_pipe_t g_agc_cs_img_write, g_agc_cs_img_read;

/* Image canary, the second stage of /mnt/usb0/evo_cs_canary: 64x64 storage
 * writes to a tiled RGBA8, a tiled RGBA16F and a linear R8 image, a barrier,
 * then texelFetch + bilinear reads of all three into a buffer. */
enum { IMG_CANARY_BLOCK = 0x200000u, IMG_CANARY_OUT = 0x40000u };
static int      g_img_canary_state;   /* 0 idle, 1 armed, 2 in flight, 3 done */
static uint8_t *g_img_canary_mem;

static void agc_img_canary_emit(void)
{
    if (g_img_canary_state != 1)
        return;
    g_img_canary_state = 3;
    if (!g_agc_cs_img_write.valid || !g_agc_cs_img_read.valid) {
        evo_boot_log("agc img canary: pipes missing");
        return;
    }
    if (!g_img_canary_mem && !(g_img_canary_mem = agc_alloc_block(IMG_CANARY_BLOCK, NULL)))
        return;
    memset(g_img_canary_mem, 0, IMG_CANARY_BLOCK);
    evo_agc_runtime_cache_flush(g_img_canary_mem, IMG_CANARY_BLOCK);
    const uint64_t base = (uint64_t)(uintptr_t)g_img_canary_mem;
    const uint64_t a = base, b = base + 0x10000u, c = base + 0x20000u,
                   out = base + IMG_CANARY_OUT;

    evo_agc_transient_ring_t *ring = &g_agc_dev.transient_ring;
    const uint32_t slot = g_agc_dev.current_slot;
    evo_agc_transient_slice_t t1, t2;
    if (evo_agc_transient_ring_alloc(ring, slot, 24 * 4, 256, &t1) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, 32 * 4, 256, &t2) != EVO_AGC_TRANSIENT_OK) {
        evo_boot_log("agc img canary: transient alloc failed");
        return;
    }
    uint32_t *w = (uint32_t *)t1.cpu, *r = (uint32_t *)t2.cpu;
    memset(w, 0, 24 * 4);
    memset(r, 0, 32 * 4);
    int rc = evo_agc_build_tsharp_render_target(w, a, 64, 64, 0) |
             evo_agc_build_tsharp_render_target(w + 8, b, 64, 64, 1) |
             evo_agc_build_tsharp_r8(w + 16, c, 64, 64, 256);
    memcpy(r, w, 24 * 4);
    rc |= evo_agc_build_ssharp_border(r + 24, 2) |
          evo_agc_build_constant_vsharp(r + 28, out, 64u * 64u * 16u);
    const uint64_t tw[1] = { t1.gpu_addr }, tr[1] = { t2.gpu_addr };
    if (rc != 0 ||
        agc_dispatch(&g_agc_cs_img_write, tw, 1, 8, 8, 1) != 0 ||
        agc_cs_barrier() != 0 ||
        agc_dispatch(&g_agc_cs_img_read, tr, 1, 8, 8, 1) != 0 ||
        evo_agc_writer_cs_partial_flush(&g_agc_dev.current_cb) != 0) {
        evo_boot_log("agc img canary: not written (rc=%d label_ok=%d)", rc, g_cs_label_ok);
        return;
    }
    g_img_canary_state = 2;
    evo_boot_log("agc img canary: dispatched A=%#llx B=%#llx C=%#llx out=%#llx",
                 (unsigned long long)a, (unsigned long long)b, (unsigned long long)c,
                 (unsigned long long)out);
}

static void agc_img_canary_check(void)
{
    if (g_img_canary_state != 2)
        return;
    g_img_canary_state = 3;
    const uint32_t *o = (const uint32_t *)(g_img_canary_mem + IMG_CANARY_OUT);
    evo_agc_runtime_cache_flush(o, 64u * 64u * 16u);
    uint32_t bad[4] = {0}, first[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    uint32_t got[4] = {0}, want[4] = {0};
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            const uint32_t i = (y * 64u + x) * 4u;
            const uint32_t ra = (x * 255u + 31u) / 63u, ga = (y * 255u + 31u) / 63u,
                           ba = (((x ^ y) & 63u) * 255u + 31u) / 63u;
            uint32_t exp[4];
            exp[0] = ra | (ga << 8) | (ba << 16) | 0xff000000u;
            exp[1] = x | (y << 8) | ((x + y) << 16) | (50u << 24);
            exp[2] = ((((x + 2u * y) & 63u) * 255u) + 31u) / 63u;
            exp[3] = exp[0];
            for (int k = 0; k < 4; ++k) {
                uint32_t v = o[i + (uint32_t)k];
                int ok = v == exp[k];
                if (!ok && (k == 0 || k == 3)) {   /* +-1 per channel */
                    ok = 1;
                    for (int ch = 0; ch < 4; ++ch) {
                        int d = (int)((v >> (8 * ch)) & 0xffu) - (int)((exp[k] >> (8 * ch)) & 0xffu);
                        if (d > 1 || d < -1) ok = 0;
                    }
                }
                if (!ok && k == 2) {
                    int d = (int)v - (int)exp[k];
                    ok = d >= -1 && d <= 1;
                }
                if (!ok) {
                    if (first[k] == UINT32_MAX) {
                        first[k] = y * 64u + x;
                        got[k] = v;
                        want[k] = exp[k];
                    }
                    bad[k]++;
                }
            }
        }
    }
    evo_boot_log("agc img canary: %s rgba8=%u/4096 fp16=%u/4096 r8=%u/4096 filtered=%u/4096 bad",
                 (bad[0] | bad[1] | bad[2] | bad[3]) ? "FAIL" : "OK",
                 bad[0], bad[1], bad[2], bad[3]);
    for (int k = 0; k < 4; ++k)
        if (bad[k])
            evo_boot_log("agc img canary: [%d] first bad px %u got %08x want %08x",
                         k, first[k], got[k], want[k]);
}

/* ---- #376 LSFG backend: pack placement (boot) ---------------------------- */

typedef struct {
    evo_lsfg_pack_t              pack;
    evo_agc_compute_metadata_t  *meta;   /* per pack pass */
    agc_compute_pipe_t          *pipe;   /* per pack pass */
    int       placed;
    int       forced;          /* /mnt/usb0/evo_lsfg */
    int       failed;          /* turned itself off for the session */
    int       logged;
    evo_lsfg_graph_t graph;
    int       graph_ok;
    uint8_t  *mem;
    size_t    mem_bytes;
    uint64_t  out_offset;      /* the generated frame, RGBA8 tiled, source size */
    uint64_t  frame;           /* next real frame index */
    uint64_t  last;            /* frame index of the last analysis */
    int       have_analysis;
    uint32_t  synth_runs;
    double    cadence;         /* unused (the per-call cadence it replaced) */
    uint64_t  pair_idx;        /* pairs analysed */
    int64_t   clk_pts;         /* media clock: pts at clk_cpu */
    int64_t   clk_cpu;         /* CLOCK_MONOTONIC us */
    int       clk_ok;
    uint32_t  clamp_lo, clamp_hi;   /* vsyncs whose phase fell outside [0,1] */
    evo_lsfg_disp_t list[128];
} agc_lsfg_t;
static agc_lsfg_t g_lsfg;
static void agc_lsfg_dump(void);
static int g_lsfg_dump_armed;   /* set after a synthesis; dumped after the fence */

#define EVO_LSFG_PACK_PATH "/data/evoplayer/lsfg/lsfg31.bin"
#define EVO_LSFG_BLOCK_BYTES ((size_t)192u << 20)

static int g_lsfg_load_rc = 1;   /* 1 = not tried */

static size_t agc_lsfg_place(uint8_t *storage, size_t used)
{
    /* The trigger file is read on first use, not here: at AGC init the USB
     * stick is not mounted yet. */
    g_lsfg_load_rc = evo_lsfg_pack_load(&g_lsfg.pack, EVO_LSFG_PACK_PATH);
    if (g_lsfg_load_rc != 0)
        return used;
    const evo_lsfg_pack_t *pk = &g_lsfg.pack;
    if (used + pk->isa_total + pk->n_passes * 512u > EVO_AGC_SHADER_STORAGE_SIZE) {
        evo_boot_log("lsfg: pack needs %u KB of shader storage, %zu KB free",
                     (pk->isa_total + pk->n_passes * 512u) >> 10,
                     (size_t)(EVO_AGC_SHADER_STORAGE_SIZE - used) >> 10);
        g_lsfg.failed = 1;
        return used;
    }
    g_lsfg.meta = (evo_agc_compute_metadata_t *)malloc(pk->n_passes * sizeof(*g_lsfg.meta));
    g_lsfg.pipe = (agc_compute_pipe_t *)malloc(pk->n_passes * sizeof(*g_lsfg.pipe));
    if (!g_lsfg.meta || !g_lsfg.pipe) {
        g_lsfg.failed = 1;
        return used;
    }
    for (uint32_t i = 0; i < pk->n_passes; ++i) {
        const evo_lsfg_pass_t *p = &pk->passes[i];
        evo_agc_compute_metadata_t *m = &g_lsfg.meta[i];
        memset(m, 0, sizeof(*m));
        m->cs_isa = p->isa;
        m->cs_isa_bytes = p->isa_bytes;
        m->rsrc1 = p->rsrc1;
        m->rsrc2 = p->rsrc2;
        m->rsrc3 = p->rsrc3;
        memcpy(m->num_thread, p->num_thread, sizeof(m->num_thread));
        m->user_sgpr_count = p->user_sgprs;
        m->global_table_dword = p->global_slot;
        for (int k = 0; k < 8; ++k)
            m->node_dword[k] = -1;
        m->node_dword[0] = p->table_slot;
        m->wave32 = p->wave32;
        m->lds_bytes = p->lds_bytes;
        used = agc_compute_place(&g_lsfg.pipe[i], m, storage, used, p->name);
    }
    g_lsfg.placed = 1;
    return used;
}

/* After the frame's fence: fold this slot's LSFG start/end timestamps into a
 * window and log it every 120 frames. The clock rate is measured against the
 * CPU clock across the window rather than assumed. */
static void agc_lsfg_ts_check(uint32_t slot)
{
    static uint64_t s_sum, s_max, s_first_ts;
    static int64_t  s_first_us;
    static uint32_t s_n;
    if (slot >= 3u || !g_cs_ts_pending[slot])
        return;
    g_cs_ts_pending[slot] = 0;
    evo_agc_runtime_cache_flush((const void *)&g_cs_ts[slot * 2u], 16);
    const uint64_t t0 = g_cs_ts[slot * 2u], t1 = g_cs_ts[slot * 2u + 1u];
    if (!t0 || t1 <= t0)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t now_us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    if (!s_first_ts) {
        s_first_ts = t0;
        s_first_us = now_us;
    }
    const uint64_t d = t1 - t0;
    s_sum += d;
    if (d > s_max)
        s_max = d;
    if (++s_n < 120u)
        return;
    const double el_us = (double)(now_us - s_first_us);
    const double mhz = el_us > 1e5 ? (double)(t0 - s_first_ts) / el_us : 0.0;
    evo_boot_log("lsfg gpu: n=%u avg=%llu max=%llu ticks, clock=%.2f MHz -> avg=%.3f ms max=%.3f ms"
                 " | phase clamps lo=%u hi=%u",
                 s_n, (unsigned long long)(s_sum / s_n), (unsigned long long)s_max, mhz,
                 mhz > 0.0 ? (double)s_sum / s_n / mhz / 1000.0 : 0.0,
                 mhz > 0.0 ? (double)s_max / mhz / 1000.0 : 0.0,
                 g_lsfg.clamp_lo, g_lsfg.clamp_hi);
    g_lsfg.clamp_lo = g_lsfg.clamp_hi = 0;
    s_sum = s_max = 0;
    s_n = 0;
}

/* -------------------------------------------------------------------------
 * Target & Surface Defaults Setup
 * ------------------------------------------------------------------------- */

static int setup_color_target(SceAgcRegister out[16], void *defaults, void *target_addr,
                              uint32_t width, uint32_t height, int comp_swap_alt)
{
    static const uint16_t target_offsets[16] = {
        0x318, 0x31b, 0x31c, 0x31d, 0x31e, 0x31f, 0x321, 0x323,
        0x324, 0x325, 0x390, 0x398, 0x3a0, 0x3a8, 0x3b0, 0x3b8
    };

    SceAgcRegister **blocks = *(SceAgcRegister ***)defaults;
    uint32_t default_count = *(uint32_t *)((uint8_t *)defaults + 0x20);

    if (!blocks || !blocks[0])
        return -1;

    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t candidate;
        out[i] = (SceAgcRegister){target_offsets[i], 0};
        for (candidate = 0; candidate < default_count; ++candidate) {
            if (blocks[0][candidate].offset == target_offsets[i]) {
                out[i].value = blocks[0][candidate].value;
                break;
            }
        }
        if (candidate == default_count)
            return -1;
    }

    uintptr_t target = (uintptr_t)target_addr;
    out[0].value = (uint32_t)(target >> 8);
    out[1].value &= 0xfc001fffu;
    /*
     * CB_COLOR0_INFO. FORMAT=COLOR_8_8_8_8 (0x28), plus COMP_SWAP=ALT in bits
     * [12:11] when comp_swap_alt is set, so the colour block stores B,G,R,A
     * instead of R,G,B,A.
     *
     * The scanout really is BGRA-ordered. Measured, not assumed: with COMP_SWAP
     * left at STD the framebuffer held ff160a05 and ffedbe00 - correct RGBA for
     * the theme's #121b2e navy and #00cdff cyan - while the panel displayed
     * those same pixels as brown and gold. So the GPU was writing the right
     * bytes and the display was reading them in the other order.
     *
     * ps5-opengl gets away with COMP_SWAP=STD because Mesa bakes the swizzle
     * into the shader for a BGRA pipe format; doing it here keeps the shader
     * exporting plain RGBA, which is what the .pipe and the texture descriptors
     * already agree on.
     *
     * Layer surfaces pass comp_swap_alt=0 and keep COMP_SWAP=STD: their memory
     * order (R,G,B,A) must match the rgba8 T# swizzle the blur/composite
     * shaders sample them with. Only the scanout backbuffer is BGRA (and is
     * sampled with the bgra8 swizzle instead).
     */
    out[2].value = (out[2].value &
                    ~(0x7cu | 0x700u | 0x1800u | 0x10000000u |
                      0x10000u | 0x8000u | 0x40000u | 0x4000u)) |
                   0x28u | 0x8000u | (comp_swap_alt ? 0x800u /* COMP_SWAP = ALT (BGRA) */ : 0u);
    out[3].value &= ~(0x7000u | 0x18000u);
    out[4].value = (out[4].value &
                    ~(0x60u | 0x0cu | 0x00100200u | 0x80000u)) |
                   0x48u;
    out[5].value = out[6].value = out[9].value = 0;
    out[10].value = (out[10].value & 0xffffff00u) | (uint32_t)(target >> 40);
    out[11].value &= 0xffffff00u;
    out[12].value &= 0xffffff00u;
    out[13].value &= 0xffffff00u;
    out[14].value = (height - 1u) | ((width - 1u) << 14);
    out[15].value = (out[15].value &
                     ~(0x1fffu | 0x7c000u | 0x03000000u | 0x44000000u)) |
                    0x6c000u | 0x01000000u | 0x44000000u;
    return 0;
}

/* -------------------------------------------------------------------------
 * Stencil / clip mask
 *
 * The old UI renderer (removed in #403) clipped to non-rectangular shapes -
 * rounded-corner containers and masked overlays - through
 * EnableClipMask()/RenderToClipMask(). The AGC interface
 * implemented neither, so those calls hit base-class no-ops: rounded containers
 * drew rounded but their children were never clipped to them (square thumbnail
 * corners), and gradient masks covered the wrong region. Anything rectangular
 * still worked, because that goes through the scissor instead.
 *
 * Register layout follows ps5-opengl's append_depth_target_state().
 * ------------------------------------------------------------------------- */

enum {
    /* DB_DEPTH_CONTROL (0x200) */
    DB_STENCIL_ENABLE   = 1u << 0,
    DB_Z_ENABLE         = 1u << 1,      /* must be on even for stencil-only */
    DB_ZFUNC_SHIFT      = 4,            /* bits [6:4] */
    DB_STENCILFUNC_SHIFT = 8,           /* bits [10:8] */
    /* Compare functions */
    DB_CMP_NEVER = 0, DB_CMP_EQUAL = 2, DB_CMP_NOTEQUAL = 5, DB_CMP_ALWAYS = 7,
    /* Stencil ops, DB_STENCIL_CONTROL (0x10b) */
    DB_STENCIL_KEEP = 0, DB_STENCIL_REPLACE = 2, DB_STENCIL_INCR_CLAMP = 3,
};

static int setup_depth_target(SceAgcRegister out[16], const uint8_t *depth,
                              const uint8_t *stencil,
                              uint32_t width, uint32_t height)
{
    static const uint16_t db_offsets[16] = {
        0x0010, 0x0011, 0x0012, 0x0013, 0x0014, 0x0015, 0x001a, 0x001b,
        0x001c, 0x001d, 0x001e, 0x0002, 0x0005, 0x0007, 0x000b, 0x000a,
    };
    const uintptr_t z = (uintptr_t)depth;
    const uintptr_t s = (uintptr_t)stencil;
    for (uint32_t i = 0; i < 16; ++i)
        out[i] = (SceAgcRegister){db_offsets[i], 0u};

    /* Exactly ps5-opengl's values. An earlier revision set FORMAT=0 here to
     * avoid allocating a depth surface, reasoning that only stencil was needed;
     * the stencil planes then never went live and every clip mask tested as
     * empty, so content inside a rounded container vanished. The depth surface
     * is allocated and configured even though the depth TEST stays off. */
    out[0].value = 0x80000183u;                 /* DB_Z_INFO: D32F, 64KB_Z_X   */
    out[1].value = 0x20000181u;                 /* DB_STENCIL_INFO: S8, 64KB_Z_X */
    out[2].value = (uint32_t)(z >> 8);          /* Z_READ_BASE        */
    out[3].value = (uint32_t)(s >> 8);          /* STENCIL_READ_BASE  */
    out[4].value = (uint32_t)(z >> 8);          /* Z_WRITE_BASE       */
    out[5].value = (uint32_t)(s >> 8);          /* STENCIL_WRITE_BASE */
    out[6].value = (uint32_t)(z >> 40);         /* Z_READ_BASE_HI     */
    out[7].value = (uint32_t)(s >> 40);         /* STENCIL_READ_BASE_HI  */
    out[8].value = (uint32_t)(z >> 40);         /* Z_WRITE_BASE_HI    */
    out[9].value = (uint32_t)(s >> 40);         /* STENCIL_WRITE_BASE_HI */
    out[13].value = (width - 1u) | ((height - 1u) << 16);
    return 0;
}

/* Emit the four stencil state registers for the current mask state. */
static void emit_stencil_state(int stencil_enable, uint32_t func, uint32_t ref,
                               uint32_t zpass_op, int colour_writes)
{
    SceAgcRegister *r = alloc_transient_cx(5);
    if (!r)
        return;
    /* Z_ENABLE with ZFUNC=ALWAYS and Z_WRITE_ENABLE off: the depth test always
     * passes and nothing is written, but the depth block stays active. Leaving
     * Z_ENABLE clear bypasses DB entirely, so the stencil op never executes and
     * every mask reads back empty - three earlier attempts at this bug were
     * looking at the stencil registers when the depth enable was the problem. */
    r[0] = (SceAgcRegister){0x0200, stencil_enable
                                ? (DB_STENCIL_ENABLE | DB_Z_ENABLE |
                                   ((uint32_t)DB_CMP_ALWAYS << DB_ZFUNC_SHIFT) |
                                   (func << DB_STENCILFUNC_SHIFT))
                                : 0u};
    r[1] = (SceAgcRegister){0x010b, (uint32_t)DB_STENCIL_KEEP |
                                    (zpass_op << 4) |
                                    ((uint32_t)DB_STENCIL_KEEP << 8)};
    /* ref | read mask | write mask | STENCILOPVAL.
     * REPLACE writes STENCILTESTVAL, but INCR/DECR step by STENCILOPVAL in bits
     * [31:24]; leaving it 0 made Intersect increment by nothing. */
    const uint32_t refmask = (ref & 0xffu) | (0xffu << 8) | (0xffu << 16) |
                             (1u << 24);
    r[2] = (SceAgcRegister){0x010c, refmask};
    r[3] = (SceAgcRegister){0x010d, refmask};
    /* CB_TARGET_MASK: writing the mask must not touch colour. */
    r[4] = (SceAgcRegister){0x008e, colour_writes ? 0x0000000fu : 0u};
    evo_agc_writer_set_cx_indirect(&g_agc_dev.current_cb, r, 5);
}

/*
 * Clip masks are OFF by default.
 *
 * The stencil path is written and the DB registers demonstrably bind
 * (z_info=0x80000183 s_info=0x20000181 in the boot log), but on hardware every
 * mask tests as empty: content drawn inside a rounded container disappears
 * while everything outside one renders normally. Until that is understood, the
 * feature fails OPEN - square corners with visible content beats rounded
 * corners with none.
 *
 * Modes: 0 = off entirely. 1 = full (write + test). 2 = DIAGNOSTIC - write the
 * masks but never enable the test, so the UI is identical to mode 0 while the
 * stencil buffer still gets written. Mode 2 plus the read-back below answers
 * "do the mask writes land at all?" without shipping a broken screen.
 *
 * Build with -DEVO_AGC_CLIP_MASK=1 to turn it fully on for debugging. The
 * counters below are logged either way; they showed the old UI renderer issuing ~13
 * masks per frame. Nothing calls this since #403.
 *
 * Ruled out by hardware, do not retry:
 *   1. DB_Z_INFO FORMAT=0 with no depth surface  - allocate D32F, use
 *      0x80000183 exactly as ps5-opengl does.
 *   2. STENCILOPVAL left 0 (bits [31:24] of DB_STENCILREFMASK) - breaks
 *      INCR/Intersect, but not plain Set.
 *   3. DB_DEPTH_CONTROL with Z_ENABLE clear - tried both with and without;
 *      neither makes the mask test pass.
 *   4. Clearing only width*height bytes of a tiled S8 surface instead of its
 *      full ~2.6 MB footprint.
 * All four are fixed in the code below and the masks still test empty, so the
 * fault is elsewhere. The next step is NOT another register guess: read the
 * stencil buffer back after a masked frame (as agc_dump_scanout does for
 * colour) and count non-zero bytes. Zero means the mask WRITE never happens and
 * the fault is in the DB/write path; non-zero means writes land and the
 * comparison is wrong. That splits the problem in one launch.
 */
#ifndef EVO_AGC_CLIP_MASK
#define EVO_AGC_CLIP_MASK 0
#endif

int evo_agc_runtime_clip_mask_supported(void)
{
    return EVO_AGC_CLIP_MASK;
}

void evo_agc_runtime_set_clip_mask(int enable)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    g_agc_dev.clip_enable_calls++;
    if (EVO_AGC_CLIP_MASK != 1)
        return;          /* mode 2 writes masks but never tests against them */
    g_agc_dev.clip_mask_enabled = enable ? 1 : 0;
    emit_stencil_state(g_agc_dev.clip_mask_enabled,
                       g_agc_dev.stencil_func_equal ? DB_CMP_EQUAL : DB_CMP_NOTEQUAL,
                       g_agc_dev.stencil_ref, DB_STENCIL_KEEP, 1);
}

void evo_agc_runtime_clip_mask_begin(int operation)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    g_agc_dev.clip_mask_calls++;
    if (!EVO_AGC_CLIP_MASK)
        return;
    uint32_t zpass;
    switch (operation) {
    case 0:  /* Set - claim a fresh value and stamp it where the geometry covers */
    case 1:  /* SetInverse - same stamp, but the test is inverted afterwards */
        if (g_agc_dev.stencil_counter >= 255u)
            g_agc_dev.stencil_counter = 0u;   /* 255 masks/frame is not a real case */
        g_agc_dev.stencil_ref = ++g_agc_dev.stencil_counter;
        g_agc_dev.stencil_func_equal = (operation == 0);
        zpass = DB_STENCIL_REPLACE;
        break;
    default: /* Intersect - increment, so only texels already carrying the
              * previous value reach ref+1 */
        g_agc_dev.stencil_ref += 1u;
        g_agc_dev.stencil_func_equal = 1;
        zpass = DB_STENCIL_INCR_CLAMP;
        break;
    }
    /* Always pass the test while writing the mask; colour writes off. */
    emit_stencil_state(1, DB_CMP_ALWAYS, g_agc_dev.stencil_ref, zpass, 0);
}

void evo_agc_runtime_clip_mask_end(void)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    if (EVO_AGC_CLIP_MASK != 1) {
        /* Diagnostic mode: stop writing the mask and restore colour writes, but
         * leave the stencil test disabled so drawing is unaffected. */
        emit_stencil_state(0, DB_CMP_ALWAYS, 0u, DB_STENCIL_KEEP, 1);
        return;
    }
    g_agc_dev.clip_mask_enabled = 1;
    emit_stencil_state(1, g_agc_dev.stencil_func_equal ? DB_CMP_EQUAL : DB_CMP_NOTEQUAL,
                       g_agc_dev.stencil_ref, DB_STENCIL_KEEP, 1);
}

/* -------------------------------------------------------------------------
 * Public AGC Runtime Lifecycle
 * ------------------------------------------------------------------------- */

/*
 * Bind a render size to the surfaces. Split out of evo_agc_runtime_init so it
 * can run twice: once with the size the caller asked for, then again once the
 * VideoOut handle exists and the panel has told us what it is actually
 * running at. Only touches CPU-side register images and offsets into memory
 * that is already carved, so the second call is free of any sce* ordering -
 * in particular it never re-opens VideoOut or allocates a queue.
 */
static int evo_agc_apply_render_size(void *agc_defaults, int w, int h)
{
    g_agc_dev.width  = w;
    g_agc_dev.height = h;

    g_agc_dev.composite_pitch = ((uint32_t)w * 4u + 255u) & ~255u;
    g_agc_dev.composite_quad  = g_agc_dev.composite_pixels +
        ((((size_t)g_agc_dev.composite_pitch * (size_t)h) + 255u) & ~(size_t)255);

    int ct0 = setup_color_target(g_agc_dev.gpu_regs->color_targets[0], agc_defaults,
                                 g_agc_dev.scanout_buffers[0], w, h, 1);
    int ct1 = setup_color_target(g_agc_dev.gpu_regs->color_targets[1], agc_defaults,
                                 g_agc_dev.scanout_buffers[1], w, h, 1);
    setup_depth_target(g_agc_dev.gpu_regs->depth_target, g_agc_dev.depth_base,
                       g_agc_dev.stencil_base, (uint32_t)w, (uint32_t)h);

    for (int i = 0; i < EVO_AGC_MAX_LAYERS; ++i) {
        evo_agc_layer_surface_t *layer = &g_agc_dev.layers[i];
        /* COMP_SWAP stays STD for layers: their R,G,B,A memory order must match
         * the rgba8 T# they are sampled back through. */
        if (setup_color_target(layer->mrt, agc_defaults, layer->cpu_base, w, h, 0) != 0) {
            printf(EVO_AGC_LOG_PREFIX "setup layer target %d failed\n", i);
            return -1;
        }
        layer->width = (uint32_t)w;
        layer->height = (uint32_t)h;
        layer->pitch_bytes = ((uint32_t)w * 4u + 255u) & ~255u;
    }
    evo_agc_runtime_cache_flush(g_agc_dev.gpu_regs, sizeof(evo_agc_gpu_regs_t));

    if (ct0 != 0 || ct1 != 0) {
        printf(EVO_AGC_LOG_PREFIX "setup_color_target failed: %d/%d\n", ct0, ct1);
        return -1;
    }
    return 0;
}

int evo_agc_runtime_init(int width, int height, int hdr)
{
    if (g_agc_dev.initialized)
        return 0;

    printf(EVO_AGC_LOG_PREFIX "Initializing Bare-Metal AGC (%dx%d, HDR=%d)...\n",
           width, height, hdr);

    memset(&g_agc_dev, 0, sizeof(g_agc_dev));
    g_agc_dev.width = width ? width : 1920;
    g_agc_dev.height = height ? height : 1080;
    g_agc_dev.is_hdr = hdr;
    g_agc_dev.last_video_trc = -1;
    g_agc_dev.video_handle = -1;
    g_agc_dev.up.cap = EVO_AGC_UPSCALE_AI;
    g_agc_dev.up.downgrade_notice = -1;
    g_agc_dev.up.net_cap = 2;
    g_agc_dev.up.restore_cap = 1;
    g_agc_dev.up.label = "Off";
    g_agc_dev.up.mem_offset[0] = g_agc_dev.up.mem_offset[1] = -1;

    /* 1. Allocate Direct Memory Pool */
    int ret = sceKernelAllocateDirectMemory(
        0, (off_t)16 * 1024 * 1024 * 1024ULL, EVO_AGC_TOTAL_DIRECT_MEM,
        EVO_AGC_DIRECT_MEM_ALIGN, EVO_AGC_DIRECT_MEM_TYPE, &g_agc_dev.direct_mem_offset);
    if (ret != 0 || g_agc_dev.direct_mem_offset < 0) {
        printf(EVO_AGC_LOG_PREFIX "Failed to allocate direct memory: %d\n", ret);
        return -1;
    }

    void *mapped = NULL;
    ret = sceKernelMapDirectMemory(&mapped, EVO_AGC_TOTAL_DIRECT_MEM,
                                   EVO_AGC_MAP_PROTECTION, 0,
                                   g_agc_dev.direct_mem_offset, EVO_AGC_DIRECT_MEM_ALIGN);
    if (ret != 0 || !mapped) {
        printf(EVO_AGC_LOG_PREFIX "Failed to map direct memory: %d\n", ret);
        sceKernelReleaseDirectMemory(g_agc_dev.direct_mem_offset, EVO_AGC_TOTAL_DIRECT_MEM);
        return -2;
    }

    g_agc_dev.direct_mem_base = (uint8_t *)mapped;
    g_agc_dev.direct_mem_bytes = EVO_AGC_TOTAL_DIRECT_MEM;
    memset(g_agc_dev.direct_mem_base, 0, g_agc_dev.direct_mem_bytes);

    /* 2. Subdivide Direct Memory */
    size_t cur_offset = 0;

    /* Scanout buffer 0 & 1 */
    g_agc_dev.scanout_buffers[0] = g_agc_dev.direct_mem_base + cur_offset;
    cur_offset += EVO_AGC_SCANOUT_STRIDE;
    g_agc_dev.scanout_buffers[1] = g_agc_dev.direct_mem_base + cur_offset;
    cur_offset += EVO_AGC_SCANOUT_STRIDE;

    /* Transient ring buffer (EVO_AGC_TRANSIENT_RING_SIZE) */
    uint8_t *transient_base = g_agc_dev.direct_mem_base + cur_offset;
    evo_agc_transient_ring_init(&g_agc_dev.transient_ring, transient_base,
                                (uint64_t)(uintptr_t)transient_base,
                                EVO_AGC_TRANSIENT_RING_SIZE,
                                EVO_AGC_FRAME_SLOTS, 256);
    cur_offset += EVO_AGC_TRANSIENT_RING_SIZE;

    /* Command buffers (3 slots, 2 MB each = 6 MB) */
    const size_t dcb_slot_bytes = 2 * 1024 * 1024;
    g_agc_dev.dcb_slot_capacity_dwords = (uint32_t)(dcb_slot_bytes / sizeof(uint32_t));
    for (int i = 0; i < EVO_AGC_FRAME_SLOTS; ++i) {
        g_agc_dev.dcb_slots[i] = (uint32_t *)(g_agc_dev.direct_mem_base + cur_offset);
        cur_offset += dcb_slot_bytes;
    }

    /* Fence markers */
    uint8_t *fence_base = g_agc_dev.direct_mem_base + cur_offset;
    for (int i = 0; i < EVO_AGC_FRAME_SLOTS; ++i) {
        g_agc_dev.fences[i] = (volatile uint32_t *)(fence_base + i * 256);
        *g_agc_dev.fences[i] = 0;
        g_agc_dev.fence_expect[i] = 0; /* 0 = never submitted, nothing to wait for */
    }
    g_agc_dev.fence_marker = 0;
    /* #123 pass-barrier label, in the same GPU-mapped fence block, well clear
     * of the per-slot fences at 0, 256, 512. */
    g_agc_dev.up.bar_label = (volatile uint32_t *)(fence_base + 0x1000);
    *g_agc_dev.up.bar_label = 0;
    evo_agc_runtime_cache_flush((const void *)g_agc_dev.up.bar_label, 4);
    g_agc_dev.up.bar_value = 0;
    g_agc_dev.up.bar_state = 0;
    /* #376 compute barrier label, its own 256 bytes after the #123 one. */
    g_cs_label = (volatile uint32_t *)(fence_base + 0x1100);
    *g_cs_label = 0;
    evo_agc_runtime_cache_flush((const void *)g_cs_label, 4);
    g_cs_ts = (volatile uint64_t *)(fence_base + 0x1200);
    memset((void *)g_cs_ts, 0, 6 * sizeof(uint64_t));
    evo_agc_runtime_cache_flush((const void *)g_cs_ts, 6 * sizeof(uint64_t));
    cur_offset += EVO_AGC_FENCE_STORAGE_SIZE;

    /* GPU-mapped registers for color targets and pipeline states */
    g_agc_dev.gpu_regs = (evo_agc_gpu_regs_t *)(g_agc_dev.direct_mem_base + cur_offset);
    cur_offset += (sizeof(evo_agc_gpu_regs_t) + 255u) & ~255u;
    memset(g_agc_dev.gpu_regs, 0, sizeof(evo_agc_gpu_regs_t));

    for (int i = 0; i < EVO_AGC_PIPE_COUNT; ++i) {
        g_agc_dev.pipelines[i].cx_regs = g_agc_dev.gpu_regs->pipes[i].cx_regs;
        g_agc_dev.pipelines[i].sh_regs = g_agc_dev.gpu_regs->pipes[i].sh_regs;
        g_agc_dev.pipelines[i].uc_regs = g_agc_dev.gpu_regs->pipes[i].uc_regs;
    }

    /* OSD composite staging texture + its quad. 256-byte aligned because a
     * GFX10 image descriptor stores address>>8. */
    {
        uint8_t *comp = g_agc_dev.direct_mem_base + cur_offset;
        comp = (uint8_t *)(((uintptr_t)comp + 255u) & ~(uintptr_t)255);
        g_agc_dev.composite_pitch =
            ((uint32_t)g_agc_dev.width * 4u + 255u) & ~255u;
        g_agc_dev.composite_pixels = comp;
        g_agc_dev.composite_quad = comp +
            ((size_t)g_agc_dev.composite_pitch * (size_t)g_agc_dev.height + 255u
             & ~(size_t)255);
        cur_offset += EVO_AGC_COMPOSITE_SIZE;
    }

    /* Stencil buffer, 2 MB aligned like the scanout: DB bases are address>>8
     * and the surface is tiled, so a tightly-aligned base is not enough. */
    {
        uint8_t *st = g_agc_dev.direct_mem_base + cur_offset;
        g_agc_dev.stencil_base =
            (uint8_t *)(((uintptr_t)st + 0x1fffffu) & ~(uintptr_t)0x1fffff);
        cur_offset += EVO_AGC_STENCIL_SIZE;

        uint8_t *dp = g_agc_dev.direct_mem_base + cur_offset;
        g_agc_dev.depth_base =
            (uint8_t *)(((uintptr_t)dp + 0x1fffffu) & ~(uintptr_t)0x1fffff);
        cur_offset += EVO_AGC_DEPTH_SIZE;
    }

    /* Layer surfaces for backdrop-filter (the old UI renderer (removed in #403; nothing calls this now)): full-canvas RGBA8 targets,
     * COMP_SWAP=STD so the rgba8 T# can sample them back. 256-byte aligned for
     * the image descriptors (base stored as >>8), and each is 32 MB - 4K RGBA8
     * needs 31.64 MB, so 4K straddles a 32 MB slot exactly. */
    for (int i = 0; i < EVO_AGC_MAX_LAYERS; ++i) {
        evo_agc_layer_surface_t *layer = &g_agc_dev.layers[i];
        uint8_t *lg = g_agc_dev.direct_mem_base + cur_offset;
        layer->cpu_base = (uint8_t *)(((uintptr_t)lg + 255u) & ~(uintptr_t)255);
        layer->gpu_addr = (uint64_t)(uintptr_t)layer->cpu_base;
        layer->pool_index = i;
        layer->in_use = 0;
        layer->pitch_bytes = 0; /* set with width/height below */
        layer->mrt = g_agc_dev.gpu_regs->layer_targets[i];
        cur_offset += EVO_AGC_LAYER_BYTES;
    }

    /* Shader storage */
    uint8_t *shader_storage = g_agc_dev.direct_mem_base + cur_offset;
    size_t shader_storage_used = 0;

    /* 3. Initialize AGC Hardware */
    ret = sceAgcInit(8);
    if (ret != 0) {
        printf(EVO_AGC_LOG_PREFIX "sceAgcInit failed: %d\n", ret);
        goto cleanup_fail;
    }

    void *agc_defaults = sceAgcGetRegisterDefaults();
    if (!agc_defaults) {
        printf(EVO_AGC_LOG_PREFIX "sceAgcGetRegisterDefaults failed\n");
        goto cleanup_fail;
    }

    g_agc_dev.agc_defaults = agc_defaults;
    /* Until Settings calls evo_agc_motion_smoothing_set_mode the GPU budget
     * allows everything; only the budget itself lowers this (#376: the LSFG
     * trigger does not go through Settings). */
    g_agc_dev.interp.cap = EVO_AGC_MOTION_SMOOTH_HIGH;

    /* 4. Setup MRT0 Color Targets for Scanouts */
    /* A failure here leaves the MRT0 registers partly zeroed, which the GPU
     * happily accepts and then draws nothing into - exactly the symptom this
     * path spent a session chasing. It was being called for its side effect
     * with the result dropped; fail the init instead. */
    int ct0 = setup_color_target(g_agc_dev.gpu_regs->color_targets[0], agc_defaults,
                                 g_agc_dev.scanout_buffers[0], g_agc_dev.width, g_agc_dev.height, 1);
    int ct1 = setup_color_target(g_agc_dev.gpu_regs->color_targets[1], agc_defaults,
                                 g_agc_dev.scanout_buffers[1], g_agc_dev.width, g_agc_dev.height, 1);
    setup_depth_target(g_agc_dev.gpu_regs->depth_target, g_agc_dev.depth_base,
                       g_agc_dev.stencil_base,
                       (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height);
    for (int i = 0; i < EVO_AGC_MAX_LAYERS; ++i) {
        evo_agc_layer_surface_t *layer = &g_agc_dev.layers[i];
        if (setup_color_target(layer->mrt, agc_defaults, layer->cpu_base,
                               (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height, 0) != 0) {
            printf(EVO_AGC_LOG_PREFIX "setup layer target %d failed\n", i);
            goto cleanup_fail;
        }
        layer->width = (uint32_t)g_agc_dev.width;
        layer->height = (uint32_t)g_agc_dev.height;
        layer->pitch_bytes = ((uint32_t)g_agc_dev.width * 4u + 255u) & ~255u;
    }
    evo_boot_log("agc stencil base=%p z_info=%#x s_info=%#x size_xy=%#x",
                 (void *)g_agc_dev.stencil_base,
                 (unsigned)g_agc_dev.gpu_regs->depth_target[0].value,
                 (unsigned)g_agc_dev.gpu_regs->depth_target[1].value,
                 (unsigned)g_agc_dev.gpu_regs->depth_target[13].value);
    evo_boot_log("agc color_target rc=%d/%d base0=%#x info=%#x (comp_swap=%u) view=%#x attrib=%#x",
                 ct0, ct1,
                 (unsigned)g_agc_dev.gpu_regs->color_targets[0][0].value,
                 (unsigned)g_agc_dev.gpu_regs->color_targets[0][2].value,
                 (unsigned)((g_agc_dev.gpu_regs->color_targets[0][2].value >> 11) & 3u),
                 (unsigned)g_agc_dev.gpu_regs->color_targets[0][1].value,
                 (unsigned)g_agc_dev.gpu_regs->color_targets[0][15].value);
    if (ct0 != 0 || ct1 != 0) {
        printf(EVO_AGC_LOG_PREFIX "setup_color_target failed: %d/%d\n", ct0, ct1);
        goto cleanup_fail;
    }

    /* 5. Compile All AGC Pipelines */
    /* Only the UI pipeline is required. The video pipelines are converted to
     * .pipe form one at a time; a missing or failed one disables that path
     * rather than aborting the whole runtime, so the UI can be brought up and
     * verified independently. */
    ret = compile_agc_pipeline(&g_agc_dev.pipelines[EVO_AGC_PIPE_UI],
                               shader_storage, &shader_storage_used,
                               &ui_screen_2d_metadata, "ui_screen_2d");
    if (ret != 0) {
        printf(EVO_AGC_LOG_PREFIX "UI pipeline failed to compile: %d\n", ret);
        goto cleanup_fail;
    }

#ifdef EVO_AGC_HAVE_VIDEO_PIPES
    static const struct {
        int pipe_id;
        const evo_agc_shader_metadata_t *meta;
        const char *name;
    } video_pipes[] = {
        {EVO_AGC_PIPE_VIDEO_NV12,   &video_yuv_nv12_metadata,     "video_yuv_nv12"},
        {EVO_AGC_PIPE_VIDEO_HDR,    &video_yuv_p010_hdr_metadata, "video_yuv_p010_hdr"},
        {EVO_AGC_PIPE_VIDEO_HLG,    &video_yuv_p010_hlg_metadata, "video_yuv_p010_hlg"},
        {EVO_AGC_PIPE_VIDEO_P010_SDR, &video_yuv_p010_sdr_metadata, "video_yuv_p010_sdr"},
        /* real HDR10 output; missing ones just keep playback tone-mapped SDR */
        {EVO_AGC_PIPE_VIDEO_HDR_PQ, &video_yuv_p010_pq_out_metadata,     "video_yuv_p010_pq_out"},
        {EVO_AGC_PIPE_VIDEO_HLG_PQ, &video_yuv_p010_hlg_pq_out_metadata, "video_yuv_p010_hlg_pq_out"},
        {EVO_AGC_PIPE_UI_PQ,        &ui_screen_2d_pq_out_metadata,       "ui_screen_2d_pq_out"},
        {EVO_AGC_PIPE_NV12_HDR,     &video_yuv_nv12_hdr_metadata,        "video_yuv_nv12_hdr"},
        {EVO_AGC_PIPE_NV12_HLG,     &video_yuv_nv12_hlg_metadata,        "video_yuv_nv12_hlg"},
        {EVO_AGC_PIPE_NV12_HDR_PQ,  &video_yuv_nv12_pq_out_metadata,     "video_yuv_nv12_pq_out"},
        {EVO_AGC_PIPE_NV12_HLG_PQ,  &video_yuv_nv12_hlg_pq_out_metadata, "video_yuv_nv12_hlg_pq_out"},
        {EVO_AGC_PIPE_VIDEO_PLANAR, &video_yuv_planar_metadata,   "video_yuv_planar"},
        /* Dolby Vision P5; without them a P5 stream plays purple/green */
        {EVO_AGC_PIPE_VIDEO_DOVI,    &video_yuv_p010_dovi_metadata,        "video_yuv_p010_dovi"},
        {EVO_AGC_PIPE_VIDEO_DOVI_PQ, &video_yuv_p010_dovi_pq_out_metadata, "video_yuv_p010_dovi_pq_out"},
        /* BT.709 SDR for HD and UHD; missing ones keep the BT.601 pipes */
        {EVO_AGC_PIPE_VIDEO_NV12_709,   &video_yuv_nv12_709_metadata,   "video_yuv_nv12_709"},
        {EVO_AGC_PIPE_VIDEO_PLANAR_709, &video_yuv_planar_709_metadata, "video_yuv_planar_709"},
        /* HDR peak mapping; missing keeps the plain PQ passthrough */
        {EVO_AGC_PIPE_VIDEO_HDR_PQ_DYN, &video_yuv_p010_pq_dyn_metadata, "video_yuv_p010_pq_dyn"},
        /* #103 upscaler. Each is optional: a missing one makes the upscaler
         * fall back a mode (AI -> Sharp -> Off), never fail the runtime. */
        {EVO_AGC_PIPE_UP_EASU,      &upscale_easu_metadata,       "upscale_easu"},
        {EVO_AGC_PIPE_UP_RCAS,      &upscale_rcas_metadata,       "upscale_rcas"},
        {EVO_AGC_PIPE_UP_A4K_FINAL, &upscale_a4k_final_metadata,  "upscale_a4k_final"},
        {EVO_AGC_PIPE_UP_S_CONV0 + 0, &upscale_a4k_s_conv0_metadata, "upscale_a4k_s_conv0"},
        {EVO_AGC_PIPE_UP_S_CONV0 + 1, &upscale_a4k_s_conv1_metadata, "upscale_a4k_s_conv1"},
        {EVO_AGC_PIPE_UP_S_CONV0 + 2, &upscale_a4k_s_conv2_metadata, "upscale_a4k_s_conv2"},
        {EVO_AGC_PIPE_UP_S_CONV0 + 3, &upscale_a4k_s_conv3_metadata, "upscale_a4k_s_conv3"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 0, &upscale_a4k_m_conv0_metadata, "upscale_a4k_m_conv0"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 1, &upscale_a4k_m_conv1_metadata, "upscale_a4k_m_conv1"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 2, &upscale_a4k_m_conv2_metadata, "upscale_a4k_m_conv2"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 3, &upscale_a4k_m_conv3_metadata, "upscale_a4k_m_conv3"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 4, &upscale_a4k_m_conv4_metadata, "upscale_a4k_m_conv4"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 5, &upscale_a4k_m_conv5_metadata, "upscale_a4k_m_conv5"},
        {EVO_AGC_PIPE_UP_M_CONV0 + 6, &upscale_a4k_m_conv6_metadata, "upscale_a4k_m_conv6"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 0, &upscale_a4k_m_acc0_metadata, "upscale_a4k_m_acc0"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 1, &upscale_a4k_m_acc1_metadata, "upscale_a4k_m_acc1"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 2, &upscale_a4k_m_acc2_metadata, "upscale_a4k_m_acc2"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 3, &upscale_a4k_m_acc3_metadata, "upscale_a4k_m_acc3"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 4, &upscale_a4k_m_acc4_metadata, "upscale_a4k_m_acc4"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 5, &upscale_a4k_m_acc5_metadata, "upscale_a4k_m_acc5"},
        {EVO_AGC_PIPE_UP_M_ACC0 + 6, &upscale_a4k_m_acc6_metadata, "upscale_a4k_m_acc6"},
        {EVO_AGC_PIPE_UP_RGB_FINAL, &upscale_a4k_rgb_final_metadata, "upscale_a4k_rgb_final"},
#include "upscale_wide_pipes.inc"
        /* #123 FSRCNNX ("Live action") */
        {EVO_AGC_PIPE_UP_FX_P0 + 0,  &upscale_fsrcnnx8_p00_metadata, "upscale_fsrcnnx8_p00"},
        {EVO_AGC_PIPE_UP_FX_P0 + 1,  &upscale_fsrcnnx8_p01_metadata, "upscale_fsrcnnx8_p01"},
        {EVO_AGC_PIPE_UP_FX_P0 + 2,  &upscale_fsrcnnx8_p02_metadata, "upscale_fsrcnnx8_p02"},
        {EVO_AGC_PIPE_UP_FX_P0 + 3,  &upscale_fsrcnnx8_p03_metadata, "upscale_fsrcnnx8_p03"},
        {EVO_AGC_PIPE_UP_FX_P0 + 4,  &upscale_fsrcnnx8_p04_metadata, "upscale_fsrcnnx8_p04"},
        {EVO_AGC_PIPE_UP_FX_P0 + 5,  &upscale_fsrcnnx8_p05_metadata, "upscale_fsrcnnx8_p05"},
        {EVO_AGC_PIPE_UP_FX_P0 + 6,  &upscale_fsrcnnx8_p06_metadata, "upscale_fsrcnnx8_p06"},
        {EVO_AGC_PIPE_UP_FX_P0 + 7,  &upscale_fsrcnnx8_p07_metadata, "upscale_fsrcnnx8_p07"},
        {EVO_AGC_PIPE_UP_FX_P0 + 8,  &upscale_fsrcnnx8_p08_metadata, "upscale_fsrcnnx8_p08"},
        {EVO_AGC_PIPE_UP_FX_P0 + 9,  &upscale_fsrcnnx8_p09_metadata, "upscale_fsrcnnx8_p09"},
        {EVO_AGC_PIPE_UP_FX_P0 + 10, &upscale_fsrcnnx8_p10_metadata, "upscale_fsrcnnx8_p10"},
        {EVO_AGC_PIPE_UP_FX_P0 + 11, &upscale_fsrcnnx8_p11_metadata, "upscale_fsrcnnx8_p11"},
        {EVO_AGC_PIPE_UP_FX_P0 + 12, &upscale_fsrcnnx8_p12_metadata, "upscale_fsrcnnx8_p12"},
        {EVO_AGC_PIPE_UP_FX_FINAL,   &upscale_fsrcnnx_final_metadata, "upscale_fsrcnnx_final"},
        /* AI RESTORE: Anime4K Restore CNN M */
        {EVO_AGC_PIPE_UP_RST_CONV0 + 0, &upscale_rst_m_conv0_metadata, "upscale_rst_m_conv0"},
        {EVO_AGC_PIPE_UP_RST_CONV0 + 1, &upscale_rst_m_conv1_metadata, "upscale_rst_m_conv1"},
        {EVO_AGC_PIPE_UP_RST_CONV0 + 2, &upscale_rst_m_conv2_metadata, "upscale_rst_m_conv2"},
        {EVO_AGC_PIPE_UP_RST_CONV0 + 3, &upscale_rst_m_conv3_metadata, "upscale_rst_m_conv3"},
        {EVO_AGC_PIPE_UP_RST_CONV0 + 4, &upscale_rst_m_conv4_metadata, "upscale_rst_m_conv4"},
        {EVO_AGC_PIPE_UP_RST_CONV0 + 5, &upscale_rst_m_conv5_metadata, "upscale_rst_m_conv5"},
        {EVO_AGC_PIPE_UP_RST_CONV0 + 6, &upscale_rst_m_conv6_metadata, "upscale_rst_m_conv6"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 0, &upscale_rst_m_acc0_metadata, "upscale_rst_m_acc0"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 1, &upscale_rst_m_acc1_metadata, "upscale_rst_m_acc1"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 2, &upscale_rst_m_acc2_metadata, "upscale_rst_m_acc2"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 3, &upscale_rst_m_acc3_metadata, "upscale_rst_m_acc3"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 4, &upscale_rst_m_acc4_metadata, "upscale_rst_m_acc4"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 5, &upscale_rst_m_acc5_metadata, "upscale_rst_m_acc5"},
        {EVO_AGC_PIPE_UP_RST_ACC0 + 6, &upscale_rst_m_acc6_metadata, "upscale_rst_m_acc6"},
        {EVO_AGC_PIPE_UP_RST_FINAL, &upscale_rst_final_metadata, "upscale_rst_final"},
        /* #105 frame interpolation (motion smoothing) */
        {EVO_AGC_PIPE_INTERP_PYR,    &interp_pyr_metadata,    "interp_pyr"},
        {EVO_AGC_PIPE_INTERP_ME,     &interp_me_metadata,     "interp_me"},
        {EVO_AGC_PIPE_INTERP_MEDIAN, &interp_median_metadata, "interp_median"},
        {EVO_AGC_PIPE_INTERP_WARP,   &interp_warp_metadata,   "interp_warp"},
    };
    for (unsigned i = 0; i < sizeof(video_pipes) / sizeof(video_pipes[0]); ++i) {
        int vrc = compile_agc_pipeline(&g_agc_dev.pipelines[video_pipes[i].pipe_id],
                                       shader_storage, &shader_storage_used,
                                       video_pipes[i].meta, video_pipes[i].name);
        if (vrc != 0)
            evo_boot_log("agc pipe %s unavailable (rc=%d); that video path is off",
                         video_pipes[i].name, vrc);
    }
#else
    evo_boot_log("agc video pipelines not built yet (.pipe conversion pending)");
#endif

    /* The backdrop-blur pipe (backdrop-filter, for the old UI renderer (removed in #403; nothing calls this now)): the fragment shader
     * owns both its BlurConstants buffer AND its source texture, so its user
     * data has a PS const table in addition to the PS texture table. Optional
     * like the video pipes - a failure just disables backdrop blur. */
    {
        int brc = compile_agc_pipeline(&g_agc_dev.pipelines[EVO_AGC_PIPE_UI_BLUR],
                                       shader_storage, &shader_storage_used,
                                       &ui_backdrop_blur_metadata, "ui_backdrop_blur");
        if (brc != 0)
            evo_boot_log("agc pipe ui_backdrop_blur unavailable (rc=%d); "
                         "backdrop-filter is off", brc);
    }

    /* The ps5-homebrew-ui draw-list pipe. Without it the kit cannot start and
     * Application shows the kit-free error screen. */
    {
        int src = compile_agc_pipeline(&g_agc_dev.pipelines[EVO_AGC_PIPE_UI_SDF],
                                       shader_storage, &shader_storage_used,
                                       &ui_sdf_metadata, "ui_sdf");
        if (src != 0)
            evo_boot_log("agc pipe ui_sdf unavailable (rc=%d); kit UI is off", src);
        int prc = compile_agc_pipeline(&g_agc_dev.pipelines[EVO_AGC_PIPE_UI_SDF_PQ],
                                       shader_storage, &shader_storage_used,
                                       &ui_sdf_pq_out_metadata, "ui_sdf_pq_out");
        if (prc != 0)
            evo_boot_log("agc pipe ui_sdf_pq_out unavailable (rc=%d); kit UI over HDR10 "
                         "keeps SDR colours", prc);
    }

    /* #376 compute pipelines: machine code only, 256-byte aligned for
     * COMPUTE_PGM_LO (address >> 8). No sceAgcCreateShader object - the
     * dispatch programs the COMPUTE_* registers itself. */
    shader_storage_used = agc_compute_place(&g_agc_cs_canary, &cs_canary_metadata,
                                            shader_storage, shader_storage_used,
                                            "cs_canary");
    shader_storage_used = agc_compute_place(&g_agc_cs_img_write, &cs_img_write_metadata,
                                            shader_storage, shader_storage_used,
                                            "cs_img_write");
    shader_storage_used = agc_compute_place(&g_agc_cs_img_read, &cs_img_read_metadata,
                                            shader_storage, shader_storage_used,
                                            "cs_img_read");
    /* The user's LSFG pack, if there is one (/data/evoplayer/lsfg/lsfg31.bin). */
    shader_storage_used = agc_lsfg_place(shader_storage, shader_storage_used);

    /* Quad index buffer for fullscreen video drawing */
    size_t qat = (shader_storage_used + 255u) & ~255u;
    g_agc_dev.quad_indices = (uint16_t *)(shader_storage + qat);
    const uint16_t initial_quad_indices[6] = { 0, 1, 2, 2, 1, 3 };
    memcpy(g_agc_dev.quad_indices, initial_quad_indices, sizeof(initial_quad_indices));
    shader_storage_used = qat + sizeof(initial_quad_indices);

    /*
     * Flush everything the GPU will DMA-read for the rest of the process's
     * life. This pool is write-back cached (memory type 12), and all of it was
     * just written by the CPU:
     *
     *   shader_storage - the shader HEADERS, the MACHINE CODE the GPU fetches
     *       instructions from, the sceAgcLinkShaders output, and the quad index
     *       buffer.
     *   gpu_regs       - the MRT0 colour targets plus every pipeline's cx/sh/uc
     *       register array. The *RegistersIndirect packets make the command
     *       processor DMA-read these at submit time, and the sh array carries
     *       SPI_SHADER_PGM_LO/HI - the shader's entry address.
     *
     * Written once, never flushed, so the GPU read stale lines for both: it was
     * being pointed at a garbage program address and fetching garbage code.
     * That is why a DCB with no draws retired its fence in 0ms while the first
     * DCB containing a draw never retired at all and wedged the GPU. The
     * per-frame flushes (DCB, transient ring) and the per-resource ones in the
     * render interface (vertices, indices, textures) were already right; these
     * two init-time regions were simply missed.
     */
    evo_agc_runtime_cache_flush(shader_storage, shader_storage_used);
    evo_agc_runtime_cache_flush(g_agc_dev.gpu_regs, sizeof(evo_agc_gpu_regs_t));
    evo_boot_log("agc init flush shader_storage=%p bytes=%zu gpu_regs=%p bytes=%zu",
                 (void *)shader_storage, shader_storage_used,
                 (void *)g_agc_dev.gpu_regs, sizeof(evo_agc_gpu_regs_t));

    /* 6. Initialize VideoOut */
    for (int attempt = 1; attempt <= 3; ++attempt) {
        g_agc_dev.video_handle = sceVideoOutOpen(0xff, 0, 0, NULL);
        if (g_agc_dev.video_handle >= 0)
            break;
        sceKernelUsleep(500000);
    }
    if (g_agc_dev.video_handle < 0) {
        printf(EVO_AGC_LOG_PREFIX "sceVideoOutOpen failed\n");
        goto cleanup_fail;
    }

    sceVideoOutSetFlipRate(g_agc_dev.video_handle, 0);

    int32_t sup120 = sceVideoOutIsOutputSupported(g_agc_dev.video_handle, 0x000000000000000FUL, NULL, NULL, 0);
    /* Returns 1 = supported, 0 = not supported (one bit of the HDMI sink's
     * supported-mode mask); negative only for a refused call. 0 is NO. */
    g_agc_dev.supports_120hz = (sup120 == 1) ? 1 : 0;
    evo_boot_log("agc display 120hz support probe rc=%d (%s)",
                 sup120, g_agc_dev.supports_120hz ? "YES" : "NO");

    g_agc_dev.output_rate = EVO_VO_RATE_DEFAULT;
    g_agc_dev.rate_supported = 1u << EVO_VO_RATE_DEFAULT;
    if (g_agc_dev.supports_120hz)
        g_agc_dev.rate_supported |= 1u << EVO_VO_RATE_119_88;
    for (int r = EVO_VO_RATE_23_976; r <= EVO_VO_RATE_50; ++r) {
        /* Logged only: set_output_rate makes one real attempt and drops the
         * rate if that is refused too. */
        int32_t src = sceVideoOutIsOutputSupported(g_agc_dev.video_handle, k_vo_rates[r].mode, NULL, NULL, 0);
        g_agc_dev.rate_supported |= 1u << r;
        evo_boot_log("agc display %s (mode %#llx) support probe rc=%d (0x%08x)",
                     k_vo_rates[r].name, (unsigned long long)k_vo_rates[r].mode, src, (unsigned)src);
    }

    /*
     * What the panel is actually running at. The render size below is still
     * whatever evo_agc_runtime_init() was handed - the UI is authored at a
     * fixed 1920x1080 canvas (ui/include/evo_metrics.h) - so this
     * is a readback, not a mode request. It is the input to deciding whether
     * rendering at the panel's own resolution is worth doing.
     */
    {
        evo_vo_resolution_status vres;
        memset(&vres, 0, sizeof(vres));
        int32_t vrc = sceVideoOutGetResolutionStatus(g_agc_dev.video_handle, &vres);
        g_agc_dev.current_refresh_rate = (int)vres.refresh_rate;
        if (vres.refresh_rate == 13) {
            g_agc_dev.is_120hz = 1;
            g_agc_dev.supports_120hz = 1;
            g_agc_dev.output_rate = EVO_VO_RATE_119_88;
            g_agc_dev.rate_supported |= 1u << EVO_VO_RATE_119_88;
        }
        evo_boot_log("agc display probe rc=%d full=%ux%u pane=%ux%u refresh_id=%llu (120hz=%d) "
                     "inches=%d render=%dx%d",
                     vrc, vres.full_width, vres.full_height,
                     vres.pane_width, vres.pane_height,
                     (unsigned long long)vres.refresh_rate,
                     g_agc_dev.is_120hz,
                     (int)vres.screen_inches,
                     g_agc_dev.width, g_agc_dev.height);


        /*
         * Drive the panel at its own resolution. The UI is resolution
         * independent (dp against the EVO_UI_DESIGN canvas), so this is a
         * render-size change, not a layout change. Clamped at
         * EVO_AGC_MAX_RENDER: the composite/depth/stencil budgets above are
         * cut for that size, and a 4K panel would need four times the 1080p
         * footprint of each.
         */
        int panel_w = (vrc == 0) ? (int)vres.full_width  : 0;
        int panel_h = (vrc == 0) ? (int)vres.full_height : 0;
        if (panel_w > 0 && panel_h > 0 &&
            (panel_w != g_agc_dev.width || panel_h != g_agc_dev.height)) {
            if (panel_w > EVO_AGC_MAX_RENDER_W || panel_h > EVO_AGC_MAX_RENDER_H) {
                evo_boot_log("agc display: panel %dx%d over the %dx%d render cap, "
                             "staying at %dx%d", panel_w, panel_h,
                             EVO_AGC_MAX_RENDER_W, EVO_AGC_MAX_RENDER_H,
                             g_agc_dev.width, g_agc_dev.height);
            } else if (evo_agc_apply_render_size(agc_defaults, panel_w, panel_h) == 0) {
                evo_boot_log("agc display: render size -> %dx%d (composite pitch %u)",
                             g_agc_dev.width, g_agc_dev.height,
                             (unsigned)g_agc_dev.composite_pitch);
            } else {
                evo_boot_log("agc display: %dx%d target setup failed, reverting to %dx%d",
                             panel_w, panel_h, width, height);
                (void)evo_agc_apply_render_size(agc_defaults, width, height);
            }
        }

        evo_vo_output_status vout;
        memset(&vout, 0, sizeof(vout));
        int32_t vorc = sceVideoOutGetOutputStatus(g_agc_dev.video_handle, &vout);
        if (vorc == 0) {
            g_agc_dev.display_dynamic_range = (int)vout.dynamic_range;
            g_agc_dev.display_resolution_token = vout.resolution;
            g_agc_dev.display_is_hdr = (vout.dynamic_range == 2 || (vout.flags & 1)) ? 1 : 0;
            evo_boot_log("agc display output probe rc=%d res_token=%u dynamic_range=%u (%s) refresh=%llu flags=%#llx",
                         vorc, vout.resolution, vout.dynamic_range,
                         vout.dynamic_range == 2 ? "HDR" : (vout.dynamic_range == 1 ? "SDR" : "Unknown"),
                         (unsigned long long)vout.refresh_rate,
                         (unsigned long long)vout.flags);
        } else {
            evo_boot_log("agc display output probe failed rc=%d", vorc);
        }
        evo_boot_log_flush();
    }

    evo_video_buffer_t video_buffers[2] = {
        {g_agc_dev.scanout_buffers[0], NULL, NULL, NULL},
        {g_agc_dev.scanout_buffers[1], NULL, NULL, NULL},
    };
    evo_video_attribute_t attr;
    memset(&attr, 0, sizeof(attr));

    uint64_t vfmt = g_agc_dev.is_hdr ? EVO_AGC_VIDEO_FORMAT_HDR : EVO_AGC_VIDEO_FORMAT_SDR;
    sceVideoOutSetBufferAttribute2(&attr, vfmt, 0,
                                   (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height,
                                   0, 0, 0);

    ret = sceVideoOutRegisterBuffers2(g_agc_dev.video_handle, 0, 0,
                                      video_buffers, 2, &attr, 0, NULL);
    /* evo_boot_log, not printf: this file's printf output never reaches
     * evo.log or klog, so every one of these diagnostics was invisible. */
    /* Both scanout bases must be 2MB aligned or the tiled display surface is
     * shuffled; mis0/mis1 are the offsets past that boundary and must read 0. */
    evo_boot_log("agc scanout align mis0=%#llx mis1=%#llx tiled_need=%#x stride=%#llx",
                 (unsigned long long)((uintptr_t)g_agc_dev.scanout_buffers[0] &
                                      (EVO_AGC_DIRECT_MEM_ALIGN - 1u)),
                 (unsigned long long)((uintptr_t)g_agc_dev.scanout_buffers[1] &
                                      (EVO_AGC_DIRECT_MEM_ALIGN - 1u)),
                 (unsigned)((((uint32_t)g_agc_dev.width + 127u) / 128u) *
                            (((uint32_t)g_agc_dev.height + 127u) / 128u) * 0x10000u),
                 (unsigned long long)EVO_AGC_SCANOUT_STRIDE);
    evo_boot_log("agc vo handle=%d register_rc=%d (0x%08x) fmt=%#llx %dx%d "
                 "buf0=%p buf1=%p memtype=%d",
                 g_agc_dev.video_handle, ret, (unsigned)ret,
                 (unsigned long long)vfmt, g_agc_dev.width, g_agc_dev.height,
                 (void *)g_agc_dev.scanout_buffers[0],
                 (void *)g_agc_dev.scanout_buffers[1],
                 EVO_AGC_DIRECT_MEM_TYPE);
    if (ret != 0 && (g_agc_dev.width != width || g_agc_dev.height != height)) {
        /*
         * VideoOut would not take the panel's own size. Nothing has been
         * registered, so going back to the size the caller asked for is just
         * a second attempt, not a re-registration.
         */
        evo_boot_log("agc vo register rc=%d at %dx%d -> falling back to %dx%d",
                     ret, g_agc_dev.width, g_agc_dev.height, width, height);
        if (evo_agc_apply_render_size(agc_defaults, width, height) == 0) {
            sceVideoOutSetBufferAttribute2(&attr, vfmt, 0,
                                           (uint32_t)g_agc_dev.width,
                                           (uint32_t)g_agc_dev.height,
                                           0, 0, 0);
            ret = sceVideoOutRegisterBuffers2(g_agc_dev.video_handle, 0, 0,
                                              video_buffers, 2, &attr, 0, NULL);
        }
    }

    if (ret != 0) {
        printf(EVO_AGC_LOG_PREFIX "sceVideoOutRegisterBuffers2 failed: %d\n", ret);
        goto cleanup_fail;
    }

    g_agc_dev.active_backbuffer = 0;
    g_agc_dev.current_slot = 0;
    g_agc_dev.video_pts[0] = INT64_MIN;
    g_agc_dev.video_pts[1] = INT64_MIN;
    memset(g_agc_dev.stage_cache, 0, sizeof(g_agc_dev.stage_cache));
    g_agc_dev.frame_counter = 0;
    g_agc_dev.flip_arg = 1;
    g_agc_dev.bound_pipeline = -1;
    /* #105: the resident Frame A/B slot numbers only ever came from
     * evo_agc_motion_smoothing_reset(), which nothing called - so they stayed
     * at the zeroed struct's 0, i.e. both frames aliased scratch slot 0, which
     * is also the upscaler's input. Set them here, where every other default
     * is set. */
    evo_agc_motion_smoothing_reset();
    g_agc_dev.initialized = 1;

    printf(EVO_AGC_LOG_PREFIX "AGC runtime successfully initialized! 100%% GPU ready.\n");
    return 0;

cleanup_fail:
    evo_agc_runtime_shutdown();
    return -1;
}

/*
 * Wait for every submitted command buffer to retire before anything it points
 * at is handed back.
 *
 * Teardown released the scanout registration and then the direct-memory pool
 * without ever asking whether the GPU was finished with them. Everything the
 * GPU reads while drawing a frame - command buffers, vertex and index data,
 * textures, the transient ring, the scanout target itself - lives in that one
 * mapping, so unregistering and releasing it while a submit is still in flight
 * leaves the GPU writing into physical pages the kernel has already reclaimed.
 * That is a kernel panic, and it is a race, which is why it does not fire every
 * time.
 *
 * The per-slot fence protocol needed to avoid it already exists for frame
 * pacing (see frame_begin): the GPU writes fence_marker into fences[slot] when
 * that slot's submit retires, fence_expect[slot] holds the value to wait for,
 * and 0 means nothing is outstanding. This waits on all of them rather than
 * just the slot about to be reused. The fence line must be invalidated before
 * every read - it sits in the same write-back pool the CPU wrote, so without
 * evicting it the CPU spins on its own stale copy forever.
 *
 * Bounded, and deliberately so: if the GPU is already wedged then no amount of
 * waiting will retire the fence, and hanging here would turn a panic on exit
 * into a hang on exit. Past the deadline we give up and release anyway, which
 * is no worse than the behaviour this replaces.
 */
static void agc_mode_switch_presented(void); /* #114, defined by set_hdr_output */

static void agc_wait_gpu_idle(unsigned timeout_ms)
{
    if (!g_agc_dev.initialized)
        return;

    int waited_any = 0;
    for (int slot = 0; slot < EVO_AGC_FRAME_SLOTS; ++slot) {
        if (!g_agc_dev.fence_expect[slot] || !g_agc_dev.fences[slot])
            continue;
        waited_any = 1;

        unsigned waited = 0;
        for (; waited < timeout_ms; ++waited) {
            evo_agc_runtime_cache_flush((const void *)g_agc_dev.fences[slot], 4);
            if (*g_agc_dev.fences[slot] == g_agc_dev.fence_expect[slot])
                break;
            sceKernelUsleep(1000);
        }

        evo_boot_log("agc shutdown: slot=%d %s after %ums (fence=%u expect=%u)",
                     slot, waited >= timeout_ms ? "STILL BUSY - releasing anyway"
                                                : "idle",
                     waited,
                     (unsigned)*g_agc_dev.fences[slot],
                     (unsigned)g_agc_dev.fence_expect[slot]);
        g_agc_dev.fence_expect[slot] = 0;
    }
    if (!waited_any)
        evo_boot_log("agc drain: no submits outstanding");
    evo_boot_log_flush();
}

void evo_agc_runtime_wait_idle(unsigned timeout_ms)
{
    agc_wait_gpu_idle(timeout_ms);
}

void evo_agc_runtime_shutdown(void)
{
    /* Order matters: drain first, then drop the scanout registration, then
     * unmap, then hand the physical pages back. */
    agc_wait_gpu_idle(500);

    evo_boot_log("agc shutdown: drained, video_handle=%d base=%p",
                 g_agc_dev.video_handle, (void *)g_agc_dev.direct_mem_base);
    evo_boot_log_flush();

    agc_upscale_release();

    if (g_agc_dev.video_handle >= 0) {
        if (g_agc_dev.output_rate != EVO_VO_RATE_DEFAULT || g_agc_dev.is_120hz) {
            evo_boot_log("agc shutdown: restoring default output mode (was %s)",
                         k_vo_rates[g_agc_dev.output_rate].name);
            sceVideoOutConfigureOutput(g_agc_dev.video_handle, k_vo_rates[EVO_VO_RATE_DEFAULT].mode, NULL, NULL, 0);
            g_agc_dev.is_120hz = 0;
            g_agc_dev.output_rate = EVO_VO_RATE_DEFAULT;
        }
        sceVideoOutUnregisterBuffers(g_agc_dev.video_handle, 0);
        sceVideoOutClose(g_agc_dev.video_handle);
        g_agc_dev.video_handle = -1;
    }

    evo_boot_log("agc shutdown: videoout closed");
    evo_boot_log_flush();

    if (g_agc_dev.direct_mem_base) {
        sceKernelMunmap(g_agc_dev.direct_mem_base, g_agc_dev.direct_mem_bytes);
        g_agc_dev.direct_mem_base = NULL;
    }
    evo_boot_log("agc shutdown: unmapped");
    evo_boot_log_flush();

    if (g_agc_dev.direct_mem_offset >= 0) {
        sceKernelReleaseDirectMemory(g_agc_dev.direct_mem_offset, g_agc_dev.direct_mem_bytes);
        g_agc_dev.direct_mem_offset = -1;
    }

    g_agc_dev.initialized = 0;
    evo_boot_log("agc shutdown: released, done");
    evo_boot_log_flush();
}

int evo_agc_runtime_is_active(void)
{
    return g_agc_dev.initialized;
}

void evo_agc_runtime_frame_begin(void)
{
    if (!g_agc_dev.initialized || g_agc_dev.frame_active)
        return;

    const uint32_t slot = g_agc_dev.current_slot;

    /* Diagnostic trace for the first dozen frames only - enough to cross every
     * slot's fence-wait more than once without spamming evo.log forever. Drop
     * once the black-screen-then-hang symptom is understood; not gated behind
     * a flag file since the very first frames are exactly what's in question
     * and there is no window to drop one in before they run. */
    static int s_trace_frames = 12;
    int tracing = s_trace_frames > 0;
    if (tracing) {
        s_trace_frames--;
        evo_boot_log("agc frame_begin slot=%u fence=%u expect=%u", slot,
                     (unsigned)*g_agc_dev.fences[slot],
                     (unsigned)g_agc_dev.fence_expect[slot]);
    }

    /* Wait for this slot's last submit to retire. The fence line must be
     * clflush'd before every read: it lives in the same write-back pool the
     * CPU wrote, so without evicting it the CPU re-reads its own stale copy
     * forever. ps5-opengl's poll loop does exactly this. Bounded so a wedged
     * GPU degrades to a dropped frame instead of hanging the render thread. */
    if (g_agc_dev.fence_expect[slot]) {
        unsigned waits = 0;
        for (; waits < 2000; ++waits) {
            evo_agc_runtime_cache_flush((const void *)g_agc_dev.fences[slot], 4);
            if (*g_agc_dev.fences[slot] == g_agc_dev.fence_expect[slot])
                break;
            sceKernelUsleep(1000);
        }
        if (waits >= 2000) {
            static int s_timeout_log = 4;
            if (s_timeout_log > 0) {
                s_timeout_log--;
                evo_boot_log("agc frame_begin slot=%u FENCE TIMEOUT fence=%u expect=%u",
                             slot, (unsigned)*g_agc_dev.fences[slot],
                             (unsigned)g_agc_dev.fence_expect[slot]);
            }
        } else if (tracing) {
            evo_boot_log("agc frame_begin slot=%u retired after %u waits", slot, waits);
        }
    }

    /*
     * Menu backdrop - dark neutral (0x0d,0x0d,0x10,0xff). In player mode the
     * video quad is drawn straight into the tiled backbuffer, so the clear is
     * normally skipped: it is an 8.3 MB CPU write plus ~130,000 clflushes,
     * 4-6 ms per frame at 1080p and far worse at 4K.
     *
     * But the quad only covers the *image*. Anything the UI composited on top
     * - OSD, scrub bar, subtitles - and everything outside a letterboxed image
     * survives into the next use of this buffer. Skipping the clear there left
     * each subtitle line stacked on the last and the OSD frozen on screen once
     * it faded out, which is only obvious when the quad is not being redrawn
     * every frame (software decode). So the clear is skipped only for a buffer
     * that carried nothing but video.
     */
    if (!g_agc_dev.is_player_mode ||
        g_agc_dev.ui_dirty[g_agc_dev.active_backbuffer]) {
        g_agc_dev.ui_dirty[g_agc_dev.active_backbuffer] = 0;
        g_agc_dev.video_pts[g_agc_dev.active_backbuffer] = INT64_MIN;
        uint32_t *backbuffer = (uint32_t *)g_agc_dev.scanout_buffers[g_agc_dev.active_backbuffer];
        if (backbuffer) {
            /* Streamed, not stored-then-flushed: this is the single biggest
             * CPU cost in the menus - 8.3 MB a frame at 1080p, 33 MB at 4K.
             * See evo_agc_runtime_stream_fill. */
            /* 0xff100d0d is dark grey only as 8-bit BGRA. On a 10:10:10:2
             * HDR scanout those bits would light one channel near full, so
             * HDR clears to black with opaque alpha. */
            evo_agc_runtime_stream_fill(backbuffer,
                                        g_agc_dev.is_hdr ? 0xc0000000u
                                        : g_agc_dev.is_player_mode ? 0xff000000u /* true-black letterbox */
                                                                   : 0xff100d0du,
                                        scanout_tiled_bytes());
        }
    }

    /* Open transient ring slot */
    /*
     * Reopen this slot's transient-ring region with the token it was sealed
     * under. This used to pass (0, 1) - a proven completion with a zero token -
     * which transient_ring_begin rejects as TOKEN_MISMATCH for any SEALED slot.
     * The return value was ignored, so each slot silently stayed sealed after
     * its first present; once all three had been used, every allocation
     * returned SLOT_BUSY, RenderGeometry bailed before drawing, and the UI
     * froze on the last frame that made it out. The fence wait above is what
     * proves the GPU is done, so the token is safe to hand back here.
     */
    int ring_rc = evo_agc_transient_ring_begin(&g_agc_dev.transient_ring, slot,
                                               g_agc_dev.ring_token[slot], 1);
    if (ring_rc != EVO_AGC_TRANSIENT_OK) {
        static int s_ring_log = 6;
        if (s_ring_log > 0) {
            s_ring_log--;
            evo_boot_log("agc frame_begin slot=%u transient_ring_begin FAILED rc=%d token=%llu",
                         slot, ring_rc,
                         (unsigned long long)g_agc_dev.ring_token[slot]);
        }
    }

    /* Initialize DCB writer for this slot */
    evo_agc_writer_init(&g_agc_dev.current_cb,
                        g_agc_dev.dcb_slots[slot],
                        g_agc_dev.dcb_slot_capacity_dwords);

    /* Wait rendering packet for VideoOut scanout safety */
    uint32_t wait_size = sceAgcDriverGetWaitRenderingPacketSizeInDwords();
    if (wait_size > 0) {
        sceAgcDriverWaitUntilSafeForRendering(&g_agc_dev.current_cb.up, wait_size, 0,
                                              (uint32_t)g_agc_dev.video_handle,
                                              g_agc_dev.active_backbuffer);
    }

    /* Set MRT0 Color Target to the current scanout backbuffer */
    evo_agc_writer_set_target(&g_agc_dev.current_cb,
                              g_agc_dev.gpu_regs->color_targets[g_agc_dev.active_backbuffer], 16);
    g_agc_dev.current_layer_target = NULL;

    /* Bind the stencil target, then zero the stencil planes for this frame.
     * Clearing once here is what lets each clip mask claim its own value
     * instead of clearing a multi-MB surface per mask. The DMA fill is CP-synced
     * so it completes before any draw in this DCB reads the buffer. */
    evo_agc_writer_set_cx_indirect(&g_agc_dev.current_cb,
                                   g_agc_dev.gpu_regs->depth_target, 16);
    if (g_agc_dev.stencil_base) {
        sceAgcDcbDmaData(&g_agc_dev.current_cb, 0u, 3u, 0u,
                         (uint64_t)(uintptr_t)g_agc_dev.stencil_base,
                         2u, 0u, 0u,
                         /* 4 MB covers the 64KB_Z_X tiled footprint of an S8
                          * 1920x1080 surface (~2.6 MB) with margin; a
                          * width*height linear fill leaves the padding dirty. */
                         (uint32_t)(4u * 1024u * 1024u),
                         0u, 0u, 1u /* cp_sync */);
    }
    g_agc_dev.stencil_ref = 0u;
    g_agc_dev.stencil_counter = 0u;
    g_agc_dev.stencil_func_equal = 1;
    g_agc_dev.clip_mask_enabled = 0;

    /* Set default viewport & scissor */
    evo_agc_writer_set_viewport(&g_agc_dev.current_cb, alloc_transient_cx(12), 0.0f, 0.0f,
                                (float)g_agc_dev.width, (float)g_agc_dev.height);
    evo_agc_writer_set_scissor(&g_agc_dev.current_cb, alloc_transient_cx(2), 0, 0,
                               (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height);
    g_agc_dev.scissor_x = 0;
    g_agc_dev.scissor_y = 0;
    g_agc_dev.scissor_w = g_agc_dev.width;
    g_agc_dev.scissor_h = g_agc_dev.height;

    /* Default blend: premultiplied alpha */
    evo_agc_writer_set_blend(&g_agc_dev.current_cb, alloc_transient_cx(2), EVO_AGC_BLEND_PREMULTIPLIED);

    g_agc_dev.bound_pipeline = -1;
    g_agc_dev.frame_has_draws = 0;
    g_agc_dev.frame_active = 1;
}

/* HDR10 output: drawing to the scanout swaps the SDR pipelines for their PQ
 * twins. Offscreen targets (layer surfaces, upscaler scratch) stay SDR - a
 * layer composited onto the scanout goes through EVO_AGC_PIPE_UI, which is
 * swapped then. */
static int agc_hdr_remap(int pipeline_id)
{
    if (!g_agc_dev.is_hdr || g_agc_dev.current_layer_target != NULL)
        return pipeline_id;
    int to = pipeline_id;
    switch (pipeline_id) {
    case EVO_AGC_PIPE_UI:         to = EVO_AGC_PIPE_UI_PQ; break;
    case EVO_AGC_PIPE_UI_SDF:     to = EVO_AGC_PIPE_UI_SDF_PQ; break;
    case EVO_AGC_PIPE_VIDEO_HDR:  to = EVO_AGC_PIPE_VIDEO_HDR_PQ; break;
    case EVO_AGC_PIPE_VIDEO_HLG:  to = EVO_AGC_PIPE_VIDEO_HLG_PQ; break;
    case EVO_AGC_PIPE_NV12_HDR:   to = EVO_AGC_PIPE_NV12_HDR_PQ; break;
    case EVO_AGC_PIPE_NV12_HLG:   to = EVO_AGC_PIPE_NV12_HLG_PQ; break;
    case EVO_AGC_PIPE_VIDEO_DOVI: to = EVO_AGC_PIPE_VIDEO_DOVI_PQ; break;
    default: break;
    }
    return g_agc_dev.pipelines[to].valid ? to : pipeline_id;
}

static int s_bound_logical = -1;   /* what the caller asked for, pre-remap */

void evo_agc_runtime_bind_pipeline(int pipeline_id)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    if (pipeline_id < 0 || pipeline_id >= EVO_AGC_PIPE_COUNT)
        return;
    s_bound_logical = pipeline_id;
    pipeline_id = agc_hdr_remap(pipeline_id);
    if (g_agc_dev.bound_pipeline == pipeline_id)
        return;

    evo_agc_pipeline_t *pipe = &g_agc_dev.pipelines[pipeline_id];
    if (!pipe->valid)
        return;

    evo_agc_writer_set_cx_indirect(&g_agc_dev.current_cb, pipe->cx_regs, pipe->cx_reg_count);
    evo_agc_writer_set_sh_indirect(&g_agc_dev.current_cb, pipe->sh_regs, pipe->sh_reg_count);
    evo_agc_writer_set_uc_indirect(&g_agc_dev.current_cb, pipe->uc_regs, pipe->uc_reg_count);

    /*
     * Rasteriser state this path never programmed, emitted AFTER the pipeline
     * registers so it wins over anything sceAgcLinkShaders put in linked_cx.
     *
     * Every one of these was left to whatever sceAgcGetRegisterDefaults()
     * happened to contain. ps5-opengl programs all of them explicitly from its
     * own pipeline state (runtime_rasterizer_control at 0x205,
     * runtime_color_control at 0x202, runtime_depth_control at 0x200) and only
     * relies on defaults for registers it never uses. With blending forced off
     * the scanout still came back completely untouched (changed=0), so no
     * fragment is reaching the colour block - and a default that culls both
     * faces, disables the viewport transform, or leaves the colour block
     * disabled produces exactly that: draws that execute, retire and export
     * nothing.
     *
     *   0x205 PA_SU_SC_MODE_CNTL - 0: cull nothing, solid fill, CCW front.
     *         UI geometry comes in both windings, so any culling silently
     *         drops half or all of the UI.
     *   0x206 PA_CL_VTE_CNTL - 0x43f: enable the viewport X/Y/Z scale+offset
     *         transform and VTX_W0_FMT. Without it clip space is never mapped
     *         through the viewport we set, so the geometry lands nowhere.
     *   0x200 DB_DEPTH_CONTROL - 0: depth test/write off. There is no depth
     *         buffer bound at all here, and a default with Z_ENABLE set kills
     *         every fragment against a target that does not exist.
     *   0x202 CB_COLOR_CONTROL - MODE=CB_NORMAL(1)<<4, ROP3=0xcc (copy).
     *         MODE=CB_DISABLE is a completely silent "write nothing".
     */
    SceAgcRegister *ff = alloc_transient_cx(4);
    if (ff) {
        ff[0] = (SceAgcRegister){0x205, 0u};
        ff[1] = (SceAgcRegister){0x206, 0x43fu};
        ff[2] = (SceAgcRegister){0x200, 0u};
        ff[3] = (SceAgcRegister){0x202, 0x00cc0010u};
        evo_agc_writer_set_cx_indirect(&g_agc_dev.current_cb, ff, 4);
    }

    g_agc_dev.bound_pipeline = pipeline_id;
}

void evo_agc_runtime_set_scissor(int x, int y, int w, int h)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    SceAgcRegister *sc = alloc_transient_cx(2);
    if (!sc)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w <= 0 || h <= 0) {
        evo_agc_writer_set_scissor(&g_agc_dev.current_cb, sc, 0, 0, 0, 0);
        g_agc_dev.scissor_x = g_agc_dev.scissor_y = 0;
        g_agc_dev.scissor_w = g_agc_dev.scissor_h = 0;
        return;
    }
    evo_agc_writer_set_scissor(&g_agc_dev.current_cb, sc,
                               (uint32_t)x, (uint32_t)y,
                               (uint32_t)(x + w), (uint32_t)(y + h));
    g_agc_dev.scissor_x = x; g_agc_dev.scissor_y = y;
    g_agc_dev.scissor_w = w; g_agc_dev.scissor_h = h;
}

void evo_agc_runtime_set_blend(int blend_mode)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    SceAgcRegister *bl = alloc_transient_cx(2);
    if (!bl)
        return;
    evo_agc_writer_set_blend(&g_agc_dev.current_cb, bl, blend_mode);
}

int evo_agc_has_layers(void)
{
    return g_agc_dev.initialized;
}

/* Clear a freshly-acquired layer surface. A pushed layer only has to
 * be transparent black within the ACTIVE SCISSOR REGION - which is what
 * evo_agc_runtime.h has always documented ("memset the scissor region + clflush,
 * not the full surface"). Wiping the whole canvas instead cost ~33 MB of stores
 * plus a 33 MB cache flush per acquire, and a blurred element takes three
 * acquires per frame; for a card-sized region this is roughly 70x less work.
 * The caller sets the backdrop scissor before acquiring, so the rect is current. */
static void layer_surface_clear(evo_agc_layer_surface_t *layer)
{
    if (!layer || !layer->cpu_base || !layer->pitch_bytes)
        return;

    int x = g_agc_dev.scissor_x, y = g_agc_dev.scissor_y;
    int w = g_agc_dev.scissor_w, h = g_agc_dev.scissor_h;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w > (int)layer->width  - x) w = (int)layer->width  - x;
    if (h > (int)layer->height - y) h = (int)layer->height - y;
    if (w <= 0 || h <= 0)
        return;

    const size_t pitch = (size_t)layer->pitch_bytes;
    const size_t span  = (size_t)w * 4u;
    uint8_t *row = layer->cpu_base + (size_t)y * pitch + (size_t)x * 4u;
    for (int i = 0; i < h; ++i, row += pitch) {
        /* Only the span just written, never the whole row: flushing whole rows
         * walked pitch/span times the cache lines - 2.8x for a sidebar-width
         * element, and this runs three times per blurred element per frame.
         * stream_fill drops the flush entirely when the span is aligned. */
        evo_agc_runtime_stream_fill(row, 0u, span);
    }
}

int evo_agc_layer_acquire(evo_agc_layer_surface_t **out)
{
    if (!g_agc_dev.initialized || !out)
        return -1;
    for (int i = 0; i < EVO_AGC_MAX_LAYERS; ++i) {
        evo_agc_layer_surface_t *layer = &g_agc_dev.layers[i];
        if (!layer->in_use) {
            layer->in_use = 1;
            /* No logging here: this runs three times per blurred element
             * per frame, and evo_log_flush() fsyncs to USB (~3-4 ms a
             * line), which cost ~42 ms/frame and pinned the UI at ~20fps. */
            layer_surface_clear(layer);
            *out = layer;
            return 0;
        }
    }
    return -1;
}

void evo_agc_layer_release(evo_agc_layer_surface_t *layer)
{
    if (!layer)
        return;
    layer->in_use = 0;
}

int evo_agc_set_layer_target(const evo_agc_layer_surface_t *layer)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return -1;

    if (layer != g_agc_dev.current_layer_target) {
        if (layer) {
            /* The layer MRT register block lives inside GPU-mapped gpu_regs
             * (carved at init, rebuilt+flushed by apply_render_size), so SetTarget
             * can DMA-read it at submit time. */
            evo_agc_writer_set_target(&g_agc_dev.current_cb, layer->mrt, 16);
        } else {
            evo_agc_writer_set_target(&g_agc_dev.current_cb,
                                      g_agc_dev.gpu_regs->color_targets[g_agc_dev.active_backbuffer],
                                      16);
        }
        g_agc_dev.current_layer_target = layer;
        /* HDR10: the same logical pipeline maps to a different variant on
         * the scanout than in a layer, so re-resolve it for the new target. */
        if (g_agc_dev.is_hdr && s_bound_logical >= 0 &&
            agc_hdr_remap(s_bound_logical) != g_agc_dev.bound_pipeline) {
            g_agc_dev.bound_pipeline = -1;
            evo_agc_runtime_bind_pipeline(s_bound_logical);
        }
        /* A target switch returns the CP to the frame's default full-canvas
         * viewport: the caller (CompositeLayers) diverges via scissor alone.
         * Re-emit the viewport here so a stale 12-register viewport block from
         * an earlier frame cannot survive into the new target. */
        SceAgcRegister *vp = alloc_transient_cx(12);
        if (vp)
            evo_agc_writer_set_viewport(&g_agc_dev.current_cb, vp, 0.0f, 0.0f,
                                        (float)g_agc_dev.width, (float)g_agc_dev.height);
    }
    return 0;
}

void evo_agc_get_scanout_layer(evo_agc_layer_surface_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->width       = (uint32_t)g_agc_dev.width;
    out->height      = (uint32_t)g_agc_dev.height;
    out->pitch_bytes = ((uint32_t)g_agc_dev.width * 4u + 255u) & ~255u;
    out->gpu_addr    = (uint64_t)(uintptr_t)g_agc_dev.scanout_buffers[g_agc_dev.active_backbuffer];
    out->cpu_base    = g_agc_dev.scanout_buffers[g_agc_dev.active_backbuffer];
    out->pool_index  = -1;
}

void evo_agc_flush_color_target(void)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;
    evo_agc_writer_flush_color_target(&g_agc_dev.current_cb);
}

void evo_agc_runtime_frame_end(void)
{
    if (!g_agc_dev.initialized || !g_agc_dev.frame_active)
        return;

    const uint32_t slot = g_agc_dev.current_slot;

    /*
     * A frame with no draws must not be presented.
     *
     * frame_begin() runs whenever the render loop wants a frame (gl_active),
     * but the UI only actually redraws a couple of times a second - the loop
     * itself runs at ~370/s. Presenting the frames in between flips a buffer
     * carrying nothing but the backdrop clear, so the panel alternates between
     * the UI and a blank screen: on hardware that reads as the UI flashing once
     * and then going black. The per-frame DCB sizes show it exactly - 2830
     * dwords when the UI drew, 68 when it did not.
     *
     * So close the frame and leave the displayed buffer alone: no submit, no
     * flip, and no back-buffer toggle. The scanout keeps showing the last frame
     * that actually had content, which is what a retained-mode UI wants.
     */
    if (!g_agc_dev.frame_has_draws) {
        /* ABORT, not seal. Sealing hands the slot a retire token that only a
         * submitted frame can ever clear: the next frame_begin calls
         * transient_ring_begin(slot, 0, 1), which sees SEALED with a zero token
         * and returns TOKEN_MISMATCH, so the slot is never reopened, every
         * subsequent alloc returns SLOT_BUSY, RenderGeometry bails before
         * drawing - and the frame is then empty for that reason, which seals it
         * again. One sealed slot and the UI never draws again. abort() is the
         * call meant for a frame that is discarded rather than submitted: it
         * drops the slot straight back to EMPTY. */
        evo_agc_transient_ring_abort(&g_agc_dev.transient_ring, slot);
        g_agc_dev.ring_token[slot] = 0u;   /* nothing outstanding on this slot */
        g_agc_dev.frame_active = 0;
        return;
    }

    /* Mirrors frame_begin's trace - the two are called once each per frame in
     * lockstep, so an independent counter here stays in sync with it. */
    static int s_trace_frames = 12;
    int tracing = s_trace_frames > 0;
    if (tracing) {
        s_trace_frames--;
        evo_boot_log("agc frame_end slot=%u dwords_before_flip=%u", slot,
                     evo_agc_writer_dwords_written(&g_agc_dev.current_cb));
    }

    /* #376: the compute canaries ride on a frame that is submitted anyway -
     * the buffer one first, the image one on a later frame. */
    if (g_cs_canary_state == 3 && g_img_canary_state == 0)
        g_img_canary_state = 1;
    else
        agc_img_canary_emit();
    agc_cs_canary_emit();

    /* Prepare this frame's fence marker up front; every mode below uses it. */
    if (++g_agc_dev.fence_marker == 0u)
        g_agc_dev.fence_marker = 1u;
    const uint32_t marker = g_agc_dev.fence_marker;
    *g_agc_dev.fences[slot] = 0;
    g_agc_dev.fence_expect[slot] = marker;
    evo_agc_runtime_cache_flush((const void *)g_agc_dev.fences[slot], 4);

    const uint64_t fence_addr = (uint64_t)(uintptr_t)g_agc_dev.fences[slot];
    g_agc_dev.flip_arg++;

    /* Flush the colour-block caches out to memory, then stamp the frame's
     * end-of-pipe fence (which also writes GPU L2 back). The flip itself is
     * issued from the CPU after the fence retires - see the note above. */
    evo_agc_writer_flush_color_target(&g_agc_dev.current_cb);
    evo_agc_writer_release_mem(&g_agc_dev.current_cb, fence_addr, marker);

    /* 3. Seal transient ring */
    /* Remember the token so the next frame_begin on this slot can reopen it. */
    g_agc_dev.ring_token[slot] = (uint64_t)g_agc_dev.flip_arg;
    evo_agc_transient_ring_seal(&g_agc_dev.transient_ring, slot,
                                g_agc_dev.ring_token[slot]);

    /* 4. Submit DCB to GPU Driver.
     *
     * Mandatory before every submit (see evo_agc_runtime_cache_flush's doc
     * comment, and the historical hardware-verified #27 present path this
     * bare-metal rewrite otherwise mirrors): everything the GPU CP is about to
     * DMA-read this frame - the command words themselves, plus every register/
     * constant/descriptor slice this frame allocated from the transient ring
     * (color target + viewport/scissor/blend registers, pipeline registers on
     * a bind, video constants, texture descriptors) - was just written by the
     * CPU into write-back memory and needs evicting before the GPU can see it.
     */
    uint32_t dwords = evo_agc_writer_dwords_written(&g_agc_dev.current_cb);
    if (dwords > g_agc_dev.dcb_peak_dwords)
        g_agc_dev.dcb_peak_dwords = dwords;
    if (!g_agc_dev.dcb_min_presented || dwords < g_agc_dev.dcb_min_presented)
        g_agc_dev.dcb_min_presented = dwords;
    g_agc_dev.presents++;
    /* A presented frame far smaller than the busiest one is a partial render
     * going to the panel over a freshly cleared buffer. Log the first few. */
    if (g_agc_dev.dcb_peak_dwords > 1000u &&
        dwords < g_agc_dev.dcb_peak_dwords / 4u) {
        static int s_partial_log = 10;
        if (s_partial_log > 0) {
            s_partial_log--;
            evo_boot_log("agc PARTIAL present frame=%llu dwords=%u peak=%u",
                         (unsigned long long)g_agc_dev.frame_counter,
                         dwords, g_agc_dev.dcb_peak_dwords);
        }
    }
    /*
     * Periodic telemetry, emitted from inside the render loop - so one line
     * rather than three, and every 600 frames rather than 120. It was three
     * USB writes every two seconds, each a visible hitch in the very frame
     * times it is meant to be measuring; it is now one write every ten.
     * Still written through: a line that does not survive a crash is no use
     * for the crashes this is here to explain.
     */
    if ((g_agc_dev.frame_counter % 600u) == 0u) {
        evo_direct_mem_stats_t dm;
        evo_direct_mem_get_stats(&dm);
        evo_boot_log(
            "agc health frame=%llu dcb=%u/%u peak=%u dcb_full=%u ring_fail=%u tex_fail=%u "
            "direct_mem=%zu/%zu peak=%zu allocs=%zu | "
            "clip_masks=%u clip_enables=%u (feature=%d) | "
            "presents=%u dcb_min_presented=%u flip_waits=%u timeouts=%u",
            (unsigned long long)g_agc_dev.frame_counter,
            dwords, g_agc_dev.dcb_slot_capacity_dwords,
            g_agc_dev.dcb_peak_dwords,
            evo_agc_writer_out_of_space_count(),
            g_agc_dev.ring_alloc_fail, g_agc_dev.tex_alloc_fail,
            dm.allocated_bytes, dm.total_bytes, dm.peak_bytes,
            dm.num_allocations,
            g_agc_dev.clip_mask_calls, g_agc_dev.clip_enable_calls,
            EVO_AGC_CLIP_MASK,
            g_agc_dev.presents, g_agc_dev.dcb_min_presented,
            g_agc_dev.flip_waits, g_agc_dev.flip_timeouts);
        evo_agc_writer_reset_out_of_space_count();
        g_agc_dev.clip_mask_calls = 0;
        g_agc_dev.clip_enable_calls = 0;
        g_agc_dev.dcb_min_presented = 0;
        g_agc_dev.presents = 0;
        g_agc_dev.flip_waits = 0;
    }
    evo_agc_runtime_cache_flush(g_agc_dev.dcb_slots[slot], (size_t)dwords * sizeof(uint32_t));
    {
        size_t ring_used = evo_agc_transient_ring_used(&g_agc_dev.transient_ring, slot);
        if (ring_used)
            evo_agc_runtime_cache_flush(g_agc_dev.transient_ring.base +
                                        g_agc_dev.transient_ring.slots[slot].offset,
                                        ring_used);
    }

    SceAgcSubmit submit = {
        .words = g_agc_dev.dcb_slots[slot],
        .count = dwords,
        .flag = 0,
        .padding = {0, 0, 0},
    };
    if (tracing)
        evo_boot_log("agc frame_end slot=%u dwords=%u submitting", slot, dwords);
    int32_t submit_rc = sceAgcDriverSubmitDcb(&submit);
    if (tracing)
        evo_boot_log("agc frame_end slot=%u submit_rc=%d", slot, submit_rc);
    if (submit_rc != 0) {
        printf(EVO_AGC_LOG_PREFIX "sceAgcDriverSubmitDcb failed: %d\n", submit_rc);
    } else {
        /* Cooperative yield the platform's GPU scheduler requires: go too long
         * between suspend points and the OS force-kills the process as a GPU
         * hang (GPU_FAULT_SUSPENDPOINT_TIMEOUT_IN_RUN_ASYNC) - which is exactly
         * what happened before this call existed. One per submitted DCB,
         * matching the historical #27 present path's SubmitDcb -> SuspendPoint
         * sequence. */
        int32_t sp_rc = sceAgcSuspendPoint();
        if (tracing)
            evo_boot_log("agc frame_end slot=%u suspend_rc=%d", slot, sp_rc);
        if (sp_rc != 0) {
            printf(EVO_AGC_LOG_PREFIX "sceAgcSuspendPoint failed: %d\n", sp_rc);
        }

        /* Mode 3: no SetFlip went into the DCB. Wait for this frame's own fence
         * so we never hand VideoOut a half-drawn buffer, then flip from the CPU
         * - the path already proven to reach the panel. */
        {
            /* #103: submit -> retire of a frame carrying upscale passes is the
             * GPU time the budget check needs (1 ms poll granularity). */
            const int has_timed_work = g_agc_dev.up.this_frame || g_agc_dev.interp.this_frame;
            struct timespec up_t0;
            if (has_timed_work)
                clock_gettime(CLOCK_MONOTONIC, &up_t0);
            /* 100 us steps on an upscaled or interpolated frame so its GPU time is measured
             * rather than rounded up to the first 1 ms poll; same 500 ms cap. */
            const unsigned step_us = has_timed_work ? 100u : 1000u;
            unsigned waits = 0;
            for (; waits < 500000u / step_us; ++waits) {
                evo_agc_runtime_cache_flush((const void *)g_agc_dev.fences[slot], 4);
                if (*g_agc_dev.fences[slot] == marker)
                    break;
                sceKernelUsleep(step_us);
            }
            agc_cs_canary_check(waits < 500000u / step_us);
            agc_img_canary_check();
            agc_lsfg_ts_check(slot);
            agc_lsfg_dump();
            if (has_timed_work) {
                struct timespec up_t1;
                clock_gettime(CLOCK_MONOTONIC, &up_t1);
                const int64_t us = (int64_t)(up_t1.tv_sec - up_t0.tv_sec) * 1000000 +
                                   (int64_t)(up_t1.tv_nsec - up_t0.tv_nsec) / 1000;
                if (g_agc_dev.up.this_frame) {
                    agc_upscale_note_gpu_time(us > 0 ? (uint64_t)us : 0u);
                    g_agc_dev.up.this_frame = 0;
                }
                if (g_agc_dev.interp.this_frame) {
                    agc_interp_note_gpu_time(us > 0 ? (uint64_t)us : 0u);
                    g_agc_dev.interp.this_frame = 0;
                }
            }
            int32_t fliprc = sceVideoOutSubmitFlip(g_agc_dev.video_handle,
                                                   g_agc_dev.active_backbuffer,
                                                   1 /* VSYNC */,
                                                   (int64_t)g_agc_dev.flip_arg);
            g_agc_dev.fence_expect[slot] = 0; /* already waited; don't re-wait */

            /*
             * Wait for the flip to actually retire before this frame ends.
             *
             * sceVideoOutSubmitFlip is asynchronous, and there are only two
             * scanout buffers. Without this wait the sequence is: flip A, then
             * clear/draw/flip B, then clear A again - while A may still be the
             * buffer the display is scanning out. The CPU memset then wipes the
             * live framebuffer top to bottom, which on screen is a black band
             * sweeping down the picture, worst while something slow is loading
             * and frames are queueing. The counters showed nothing because no
             * draw was ever dropped: the content was correct, it was being
             * erased after the fact.
             *
             * ps5-opengl's native runtime does exactly this poll
             * (wait_for_flip_marker: get_flip_status until status[3] == marker).
             * status[3] carries the flip_arg of the last completed flip.
             * Bounded so a stalled display degrades to tearing, not a hang.
             */
            if (fliprc == 0) {
                uint64_t status[16];
                unsigned fwaits = 0;
                for (; fwaits < 120u; ++fwaits) {
                    memset(status, 0, sizeof(status));
                    if (sceVideoOutGetFlipStatus(g_agc_dev.video_handle, status) == 0 &&
                        status[3] == (uint64_t)g_agc_dev.flip_arg)
                        break;
                    sceVideoOutWaitVblank(g_agc_dev.video_handle);
                }
                g_agc_dev.flip_waits += fwaits;
                if (fwaits >= 120u)
                    g_agc_dev.flip_timeouts++;
                agc_mode_switch_presented();
            }

            /* Frame 40: late enough that the UI has drawn a real screen, and the
             * fence above guarantees the GPU is done with this buffer. */
            static int s_dumped = 0;
            if (!s_dumped && g_agc_dev.frame_counter >= 40) {
                s_dumped = 1;
                evo_agc_runtime_cache_flush(
                    g_agc_dev.scanout_buffers[g_agc_dev.active_backbuffer],
                    (size_t)g_agc_dev.width * (size_t)g_agc_dev.height * 4u);
                agc_dump_scanout((const uint32_t *)
                                     g_agc_dev.scanout_buffers[g_agc_dev.active_backbuffer],
                                 g_agc_dev.width, g_agc_dev.height);
            }
            if (tracing)
                evo_boot_log("agc frame_end slot=%u cpu_flip buf=%d waits=%u "
                             "fence=%u marker=%u rc=%d",
                             slot, g_agc_dev.active_backbuffer, waits,
                             (unsigned)*g_agc_dev.fences[slot],
                             (unsigned)marker, fliprc);
        }
    }

    /* 5. Flip buffers and advance slot */
    g_agc_dev.active_backbuffer = 1 - g_agc_dev.active_backbuffer;
    g_agc_dev.current_slot = (g_agc_dev.current_slot + 1) % EVO_AGC_FRAME_SLOTS;
    g_agc_dev.frame_counter++;
    g_agc_dev.frame_active = 0;

    /* #237 diagnostic: the capture card shows a black frame about every 2 s while the Web
     * section runs, with the picture jumping ahead ~3 frames. Log every gap between two
     * presents over 30 ms; klog prints it beside SceShellCore's 2-second memory statistics. */
    {
        static int64_t s_last_present_us;
        static unsigned s_hitches;
        struct timespec hts;
        clock_gettime(CLOCK_MONOTONIC, &hts);
        const int64_t now_us = (int64_t)hts.tv_sec * 1000000 + hts.tv_nsec / 1000;
        if (s_last_present_us && now_us - s_last_present_us > 30000 && s_hitches < 400) {
            ++s_hitches;
            evo_boot_log("agc hitch: %d ms between presents (frame %u, hitch #%u)",
                         (int)((now_us - s_last_present_us) / 1000),
                         (unsigned)g_agc_dev.frame_counter, s_hitches);
        }
        s_last_present_us = now_us;
    }
}

void evo_agc_runtime_present(void)
{
    evo_agc_runtime_frame_end();
}

/*
 * Mark the buffer being drawn now as carrying UI pixels, so the next frame that
 * reuses it clears first. Called by the render loop after the UI pass on the
 * player screen; harmless outside player mode, where every frame clears anyway.
 */
void evo_agc_runtime_note_ui_drawn(void)
{
    if (!g_agc_dev.initialized)
        return;
    g_agc_dev.ui_dirty[g_agc_dev.active_backbuffer] = 1;
}

/*
 * There are two scanout buffers, and in player mode frame_begin deliberately
 * skips the clear for a buffer that carried nothing but video. A present whose
 * frame did not redraw the video quad therefore puts the picture from two
 * presents ago back on the panel - the image flicks between the current frame
 * and the previous one instead of simply holding, which is what a paused
 * picture, a decoder hiccup and the settle after a seek all looked like.
 *
 * The render loop asks whether the buffer it is about to draw into already
 * holds this PTS and redraws the quad when it does not, so a frame slower than
 * the panel is blitted into both buffers before it stops being redrawn.
 * Queried before the blit and stamped after it, both while active_backbuffer
 * still names the buffer being drawn - frame_end flips it afterwards.
 */
/* #352 diagnostics: frame_begin will clear the buffer it opens next (it
 * carried UI the last time it was drawn). */
int evo_agc_runtime_backbuffer_ui_dirty(void)
{
    return g_agc_dev.initialized && g_agc_dev.is_player_mode &&
           g_agc_dev.ui_dirty[g_agc_dev.active_backbuffer];
}

/* #352 diagnostics: one word from the middle of the buffer being drawn. */
uint32_t evo_agc_runtime_backbuffer_probe(void)
{
    if (!g_agc_dev.initialized)
        return 0;
    const uint32_t *buf = (const uint32_t *)g_agc_dev.scanout_buffers[g_agc_dev.active_backbuffer];
    return buf ? buf[scanout_tiled_bytes() / 8] : 0;
}

int evo_agc_runtime_video_slot_stale(int64_t pts_us)
{
    if (!g_agc_dev.initialized)
        return 0;
    /* #352: a buffer that carried UI (OSD, toast, pause, scrub) is cleared by
     * the next frame_begin, so it no longer holds this frame even when its PTS
     * stamp says it does. Without this, the refresh after an overlay went away
     * (and before the next decoded frame) flipped the cleared buffer: one or
     * two black frames, every time an overlay ended on a 24/25/30 fps file. */
    if (g_agc_dev.is_player_mode && g_agc_dev.ui_dirty[g_agc_dev.active_backbuffer])
        return 1;
    return g_agc_dev.video_pts[g_agc_dev.active_backbuffer] != pts_us;
}

void evo_agc_runtime_note_video_pts(int64_t pts_us)
{
    if (!g_agc_dev.initialized)
        return;
    g_agc_dev.video_pts[g_agc_dev.active_backbuffer] = pts_us;
}

void evo_agc_runtime_set_player_mode(int is_player)
{
    if (g_agc_dev.is_player_mode == is_player)
        return;
    g_agc_dev.is_player_mode = is_player;
    /* a new file decides HDR10 by its own first frame, not the last file's */
    g_agc_dev.last_video_trc = -1;
    g_agc_dev.up.net_valid = 0;
    evo_agc_motion_smoothing_reset();
    if (is_player) {
        /* Clear both scanout buffers once upon entering player mode so letterbox borders are dark */
        for (int b = 0; b < 2; ++b) {
            uint32_t *buf = (uint32_t *)g_agc_dev.scanout_buffers[b];
            if (buf) {
                evo_agc_runtime_stream_fill(buf, g_agc_dev.is_hdr ? 0xc0000000u : 0xff100d0du,
                                            scanout_tiled_bytes());
            }
            g_agc_dev.video_pts[b] = INT64_MIN;
        }
        memset(g_agc_dev.stage_cache, 0, sizeof(g_agc_dev.stage_cache));
    }
}

/*
 * Capture the front buffer as linear BGRA.
 *
 * The scanout is TILED. It is registered with tiling mode 0 (tile, not
 * linear) in both sceVideoOutSetBufferAttribute2 call sites, which is why the
 * bases have to be 2 MB aligned and why the diagnostic above sizes the
 * surface in 64 KB tiles. This function used to walk it as if it were linear:
 *
 *     memcpy(bgra + y * width, src + y * g_agc_dev.width, w * 4);
 *
 * which reads a swizzled surface in raster order and produces horizontal
 * streak garbage. Every screenshot EVO has ever written looked like that; the
 * earlier screenshot fixes corrected the button binding, the toast and the
 * byte order, but nothing ever corrected the layout.
 *
 * The de-swizzle is the inverse of the old CPU present path (pp/src/tile_copy.c,
 * deleted with the software presenter in GL-4) and uses the same table, which
 * is still in the tree:
 *
 *     tiled_index = TILE_HEIGHT * (y / TILE_HEIGHT) * surface_w      [tile row]
 *                 + TILE_SIZE   * (x / TILE_WIDTH)                   [tile in row]
 *                 + PS5_tilemap[y % TILE_HEIGHT][x % TILE_WIDTH]     [within tile]
 *
 * tile_copy wrote linear -> tiled with exactly this address; reading it back
 * the other way is the same expression with source and destination swapped.
 * Verified before it was written: the formula was applied offline to a 4K
 * capture pulled off the console, and turned that streaked image into a
 * pixel-correct Settings screen.
 *
 * Single-threaded and only called for a screenshot, so the per-pixel table
 * lookup does not need the worker pool tile_copy had for per-frame present.
 */
/*
 * HDR10 scanout -> an SDR picture a screenshot can show.
 *
 * In HDR the scanout is not 0xAARRGGBB: it is R10G10B10A2 (R in bits 20-29,
 * B in 0-9, as evo_agc_probe_rgb reads it), BT.2020 primaries, PQ-encoded.
 * Copied as if it were 8-bit it is psychedelic noise (hardware, 2026-10-01:
 * a 4K Dolby Vision/HDR10 film looked like a broken decode in every capture,
 * while playback was fine). So each pixel is decoded: PQ -> nits, SDR
 * reference white (203 nits, BT.2408) = 1.0, BT.2020 -> BT.709, an extended
 * Reinhard roll-off for highlights, then the sRGB curve. Tables keep a 4K
 * frame to a few hundred ms; this only runs for a screenshot.
 */
static float   s_pq_lin[1024];   /* 10-bit PQ code -> linear, 1.0 = 203 nits */
static uint8_t s_srgb[4096];     /* linear [0,1] -> sRGB 8-bit */
static int     s_hdr_luts;

static void hdr_shot_luts(void)
{
    if (s_hdr_luts) return;
    const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
    const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f;
    const float c3 = 2392.0f / 4096.0f * 32.0f;
    for (int i = 0; i < 1024; ++i) {
        float e  = powf((float)i / 1023.0f, 1.0f / m2);
        float num = e - c1;
        if (num < 0.0f) num = 0.0f;
        float nits = 10000.0f * powf(num / (c2 - c3 * e), 1.0f / m1);
        s_pq_lin[i] = nits / 203.0f;
    }
    for (int i = 0; i < 4096; ++i) {
        float l = (float)i / 4095.0f;
        float v = l <= 0.0031308f ? 12.92f * l : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
        int q = (int)(v * 255.0f + 0.5f);
        s_srgb[i] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
    }
    s_hdr_luts = 1;
}

static inline uint8_t hdr_shot_channel(float x)
{
    /* Extended Reinhard, white at 4x reference: SDR-range content stays close
     * to as-mastered, highlights roll off instead of clipping flat. */
    if (x < 0.0f) x = 0.0f;
    const float w2 = 16.0f;
    x = x * (1.0f + x / w2) / (1.0f + x);
    if (x > 1.0f) x = 1.0f;
    return s_srgb[(int)(x * 4095.0f + 0.5f)];
}

static void hdr_shot_convert(uint32_t *px, size_t n)
{
    hdr_shot_luts();
    for (size_t i = 0; i < n; ++i) {
        const uint32_t v = px[i];
        const float r = s_pq_lin[(v >> 20) & 0x3FF];
        const float g = s_pq_lin[(v >> 10) & 0x3FF];
        const float b = s_pq_lin[v & 0x3FF];
        /* BT.2020 -> BT.709, linear light */
        const float r7 =  1.6605f * r - 0.5876f * g - 0.0728f * b;
        const float g7 = -0.1246f * r + 1.1329f * g - 0.0083f * b;
        const float b7 = -0.0182f * r - 0.1006f * g + 1.1187f * b;
        px[i] = 0xFF000000u | ((uint32_t)hdr_shot_channel(r7) << 16) |
                ((uint32_t)hdr_shot_channel(g7) << 8) | (uint32_t)hdr_shot_channel(b7);
    }
}

void evo_agc_runtime_read_scanout(uint32_t *bgra, int width, int height)
{
    if (!g_agc_dev.initialized || !bgra || width <= 0 || height <= 0)
        return;
    /* frame_end flips active_backbuffer AFTER handing the just-rendered one to
     * VideoOut, so the buffer actually on screen is the other one. */
    const int front = 1 - g_agc_dev.active_backbuffer;
    const uint32_t *src = (const uint32_t *)g_agc_dev.scanout_buffers[front];
    if (!src)
        return;

    const int sw = g_agc_dev.width;
    const int w  = width  < sw ? width  : sw;
    const int h  = height < g_agc_dev.height ? height : g_agc_dev.height;
    if (w <= 0 || h <= 0)
        return;

    /*
     * The GPU wrote this buffer; the CPU's copy of those lines is stale. Evict
     * before reading or every capture returns whatever the CPU last put there
     * (i.e. the backdrop clear), which would make a working GPU frame look
     * black in a screenshot.
     *
     * Flush the tiled extent, not w*h: the last tile row reaches past the
     * visible pixel count, and a partly-stale tail shows up as torn blocks.
     */
    {
        size_t last = (size_t)((h - 1) >> PS5_TILE_H_SHIFT) * PS5_TILE_HEIGHT * (size_t)sw
                    + (size_t)((w - 1) >> PS5_TILE_W_SHIFT) * PS5_TILE_SIZE
                    + (PS5_TILE_SIZE - 1);
        size_t bytes = (last + 1u) * sizeof(uint32_t);
        if (bytes > (size_t)EVO_AGC_SCANOUT_STRIDE)
            bytes = (size_t)EVO_AGC_SCANOUT_STRIDE;
        evo_agc_runtime_cache_flush(src, bytes);
    }

    for (int y = 0; y < h; ++y) {
        const unsigned short *lut = PS5_tilemap[y & PS5_TILE_H_MASK];
        const size_t row_base =
            (size_t)(y >> PS5_TILE_H_SHIFT) * PS5_TILE_HEIGHT * (size_t)sw;
        uint32_t *dst = bgra + (size_t)y * (size_t)width;

        for (int x0 = 0; x0 < w; x0 += PS5_TILE_WIDTH) {
            const uint32_t *tile = src + row_base +
                ((size_t)(x0 >> PS5_TILE_W_SHIFT) * (size_t)PS5_TILE_SIZE);
            int n = w - x0;
            if (n > PS5_TILE_WIDTH)
                n = PS5_TILE_WIDTH;
            for (int k = 0; k < n; ++k)
                dst[x0 + k] = tile[lut[k]];
        }
        /* HDR10: 10-bit PQ words, not 8-bit BGRA - convert the row. */
        if (g_agc_dev.is_hdr)
            hdr_shot_convert(dst, (size_t)w);
    }
}

int evo_agc_probe_rgb(uint8_t *rgb, int n)
{
    if (!g_agc_dev.initialized || !rgb || n <= 0)
        return 0;
    const int front = 1 - g_agc_dev.active_backbuffer;
    const uint32_t *src = (const uint32_t *)g_agc_dev.scanout_buffers[front];
    if (!src)
        return 0;

    const int sw = g_agc_dev.width;
    const int sh = g_agc_dev.height;
    if (sw <= 0 || sh <= 0)
        return 0;

    const int is_hdr = g_agc_dev.is_hdr;

    static const float kGolden = 0.61803398875f;
    float fx = 0.5f, fy = 0.5f;
    for (int i = 0; i < n; i++) {
        /* Low-discrepancy additive recurrence sequence, inset from edges */
        fx += kGolden;        if (fx >= 1.0f) fx -= 1.0f;
        fy += kGolden * 0.5f; if (fy >= 1.0f) fy -= 1.0f;
        int x = (int)((0.1f + 0.8f * fx) * (float)sw);
        int y = (int)((0.1f + 0.8f * fy) * (float)sh);
        if (x < 0) x = 0; if (x >= sw) x = sw - 1;
        if (y < 0) y = 0; if (y >= sh) y = sh - 1;

        const unsigned short *lut = PS5_tilemap[y & PS5_TILE_H_MASK];
        const size_t row_base =
            (size_t)(y >> PS5_TILE_H_SHIFT) * PS5_TILE_HEIGHT * (size_t)sw;
        const uint32_t *tile = src + row_base +
            ((size_t)(x >> PS5_TILE_W_SHIFT) * (size_t)PS5_TILE_SIZE);
        const uint32_t *pixel_addr = &tile[lut[x & PS5_TILE_W_MASK]];

        evo_agc_runtime_cache_flush(pixel_addr, sizeof(uint32_t));
        uint32_t px = *pixel_addr;

        if (is_hdr) {
            /* 10:10:10:2 Bgr10A2 -> scale 10-bit to 8-bit */
            rgb[i * 3 + 0] = (uint8_t)(((px >> 20) & 0x3FF) >> 2); /* R */
            rgb[i * 3 + 1] = (uint8_t)(((px >> 10) & 0x3FF) >> 2); /* G */
            rgb[i * 3 + 2] = (uint8_t)((px         & 0x3FF) >> 2); /* B */
        } else {
            /* 8:8:8:8 Bgra8 */
            rgb[i * 3 + 0] = (uint8_t)((px >> 16) & 0xFF);         /* R */
            rgb[i * 3 + 1] = (uint8_t)((px >> 8)  & 0xFF);         /* G */
            rgb[i * 3 + 2] = (uint8_t)(px         & 0xFF);         /* B */
        }
    }
    return n;
}

void evo_agc_runtime_note_draw(void)
{
    g_agc_dev.frame_has_draws = 1;
}

void evo_agc_runtime_note_drop(int kind)
{
    if (kind == 0)
        g_agc_dev.ring_alloc_fail++;
    else
        g_agc_dev.tex_alloc_fail++;
}

evo_agc_user_data_layout_t evo_agc_runtime_get_user_data_layout(int pipeline_id)
{
    evo_agc_user_data_layout_t empty = {0, 0, -1, -1, -1, -1};
    if (pipeline_id < 0 || pipeline_id >= EVO_AGC_PIPE_COUNT ||
        !g_agc_dev.pipelines[pipeline_id].valid)
        return empty;
    return g_agc_dev.pipelines[pipeline_id].user_data;
}

uint64_t evo_agc_runtime_get_pipe_draw_modifier(int pipeline_id)
{
    if (pipeline_id < 0 || pipeline_id >= EVO_AGC_PIPE_COUNT ||
        !g_agc_dev.pipelines[pipeline_id].valid)
        return 0;
    return g_agc_dev.pipelines[pipeline_id].draw_modifier;
}

SceAgcCommandBuffer *evo_agc_runtime_get_current_cb(void)
{
    return g_agc_dev.frame_active ? &g_agc_dev.current_cb : NULL;
}

evo_agc_transient_ring_t *evo_agc_runtime_get_transient_ring(void)
{
    return &g_agc_dev.transient_ring;
}

uint32_t evo_agc_runtime_get_current_slot(void)
{
    return g_agc_dev.current_slot;
}

void evo_agc_runtime_get_size(int *width, int *height)
{
    if (width) *width = g_agc_dev.width;
    if (height) *height = g_agc_dev.height;
}

int evo_agc_runtime_is_display_hdr(void)
{
    return g_agc_dev.initialized ? g_agc_dev.display_is_hdr : 0;
}

int evo_agc_runtime_get_display_dynamic_range(void)
{
    return g_agc_dev.initialized ? g_agc_dev.display_dynamic_range : 0;
}

int evo_agc_runtime_supports_120hz(void)
{
    return g_agc_dev.initialized ? g_agc_dev.supports_120hz : 0;
}

int evo_agc_runtime_is_120hz(void)
{
    return g_agc_dev.initialized ? g_agc_dev.is_120hz : 0;
}

int evo_agc_runtime_get_refresh_rate(void)
{
    return g_agc_dev.initialized ? g_agc_dev.current_refresh_rate : 0;
}

/* CB_COLOR0_INFO is word 2 of every block setup_color_target() builds (the
 * upscaler patches the same word for its FP16 targets). FORMAT is bits 2..6:
 * COLOR_8_8_8_8 = 10, COLOR_2_10_10_10 = 9. NUMBER_TYPE stays UNORM and
 * COMP_SWAP stays ALT, so the 10:10:10:2 word is BGR ordered like the
 * 8-bit one - matching Bgr10A2Bt2100Pq. */
static void agc_scanout_set_10bit(int ten_bit)
{
    for (int i = 0; i < 2; ++i) {
        SceAgcRegister *ct = g_agc_dev.gpu_regs->color_targets[i];
        ct[2].value = (ct[2].value & ~0x7cu) | ((ten_bit ? 9u : 10u) << 2);
    }
    evo_agc_runtime_cache_flush(g_agc_dev.gpu_regs, sizeof(evo_agc_gpu_regs_t));
}

int32_t sceVideoOutSubmitChangeBufferAttribute2(int32_t handle, int32_t set_index,
                                                const void *attribute, const void *option);

static int64_t agc_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + (int64_t)ts.tv_nsec / 1000;
}

/*
 * #114: every output-mode change blanks the TV while it re-locks, and the
 * blocking part (ConfigureOutput) used to be invisible in evo.log. Note the
 * switch here; agc_mode_switch_presented() logs the time to the first frame
 * that reached the screen after it. The TV's own re-lock comes on top.
 */
static void agc_mode_switch_note(const char *what, int64_t t0_us)
{
    g_agc_dev.mode_switch_what = what;
    g_agc_dev.mode_switch_t0_us = t0_us;
    g_agc_dev.mode_switch_block_ms = (int)((agc_now_us() - t0_us) / 1000);
    evo_boot_log("agc mode switch: %s blocked %d ms", what, g_agc_dev.mode_switch_block_ms);
}

static void agc_mode_switch_presented(void)
{
    if (!g_agc_dev.mode_switch_what)
        return;
    evo_boot_log("agc mode switch: %s -> first frame on screen +%d ms (blocked %d ms)",
                 g_agc_dev.mode_switch_what,
                 (int)((agc_now_us() - g_agc_dev.mode_switch_t0_us) / 1000),
                 g_agc_dev.mode_switch_block_ms);
    g_agc_dev.mode_switch_what = NULL;
}

int evo_agc_runtime_mode_switch_pending(void)
{
    return (g_agc_dev.initialized && g_agc_dev.mode_switch_what) ? 1 : 0;
}

int evo_agc_runtime_set_hdr_output(int enable)
{
    enable = enable ? 1 : 0;
    if (!g_agc_dev.initialized || g_agc_dev.video_handle < 0)
        return -1;
    if (g_agc_dev.frame_active) {
        evo_boot_log("agc hdr: switch requested mid-frame - refused");
        return -1;
    }
    if (enable == g_agc_dev.is_hdr)
        return 0;
    if (enable && !g_agc_dev.pipelines[EVO_AGC_PIPE_VIDEO_HDR_PQ].valid) {
        evo_boot_log("agc hdr: PQ video pipeline missing - staying SDR");
        return -1;
    }

    const uint64_t vfmt = enable ? EVO_AGC_VIDEO_FORMAT_HDR : EVO_AGC_VIDEO_FORMAT_SDR;
    evo_boot_log("agc hdr: switching scanout to %s (fmt=%#llx)",
                 enable ? "HDR10 Bgr10A2Bt2100Pq" : "SDR Bgra8",
                 (unsigned long long)vfmt);
    evo_boot_log_flush();
    const int64_t switch_t0 = agc_now_us();

    /* No GPU write in the old format may land after the retype. */
    agc_wait_gpu_idle(200);

    /*
     * Retype the registered set in place, applied by VideoOut at the next
     * flip - the call games use to toggle HDR. NOT unregister + register:
     * the set on screen can't be unregistered (0x80290009 RESOURCE_BUSY,
     * hardware 2026-09-28), the re-register then hits 0x80290010
     * SLOT_OCCUPIED, and that failed sequence once left the next present
     * hanging - the "display went blank" run. A refusal here changes
     * nothing, so playback just carries on in SDR.
     */
    evo_video_attribute_t attr;
    memset(&attr, 0, sizeof(attr));
    sceVideoOutSetBufferAttribute2(&attr, vfmt, 0,
                                   (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height,
                                   0, 0, 0);
    int32_t rc = sceVideoOutSubmitChangeBufferAttribute2(g_agc_dev.video_handle, 0, &attr, NULL);
    evo_boot_log("agc hdr: SubmitChangeBufferAttribute2 rc=%d (0x%08x)", rc, (unsigned)rc);
    if (rc != 0) {
        evo_boot_log("agc hdr: display refused the %s attribute - unchanged",
                     enable ? "HDR10" : "SDR");
        evo_boot_log_flush();
        return -1;
    }

    agc_scanout_set_10bit(enable);
    g_agc_dev.is_hdr = enable;
    agc_mode_switch_note(enable ? "HDR10 on" : "HDR10 off", switch_t0);
    /* Both buffers still hold pixels in the old format: clear them on their
     * next use, and redraw the video into each. */
    g_agc_dev.ui_dirty[0] = g_agc_dev.ui_dirty[1] = 1;
    g_agc_dev.video_pts[0] = g_agc_dev.video_pts[1] = INT64_MIN;
    g_agc_dev.bound_pipeline = -1;
    g_agc_dev.up.net_valid = 0;

    evo_vo_output_status vout;
    memset(&vout, 0, sizeof(vout));
    int32_t vorc = sceVideoOutGetOutputStatus(g_agc_dev.video_handle, &vout);
    evo_boot_log("agc hdr: now %s - output status rc=%d dynamic_range=%u (%s) flags=%#llx",
                 enable ? "HDR10" : "SDR", vorc, vout.dynamic_range,
                 vout.dynamic_range == 2 ? "HDR" : (vout.dynamic_range == 1 ? "SDR" : "unknown"),
                 (unsigned long long)vout.flags);
    evo_boot_log_flush();
    return 0;
}

int evo_agc_runtime_hdr_output_active(void)
{
    return g_agc_dev.initialized ? g_agc_dev.is_hdr : 0;
}

int evo_agc_runtime_last_video_trc(void)
{
    return g_agc_dev.initialized ? g_agc_dev.last_video_trc : -1;
}

int evo_agc_runtime_set_120hz(int enable)
{
    if (enable && !g_agc_dev.supports_120hz) {
        evo_boot_log("agc: 120hz requested but not supported by display");
        return -1;
    }
    return evo_agc_runtime_set_output_rate(enable ? EVO_VO_RATE_119_88 : EVO_VO_RATE_DEFAULT);
}

evo_vo_rate evo_agc_runtime_get_output_rate(void)
{
    return g_agc_dev.initialized ? g_agc_dev.output_rate : EVO_VO_RATE_DEFAULT;
}

int evo_agc_runtime_supports_output_rate(evo_vo_rate rate)
{
    if (!g_agc_dev.initialized || (unsigned)rate >= EVO_VO_RATE_COUNT)
        return 0;
    return (g_agc_dev.rate_supported >> rate) & 1u;
}

const char *evo_agc_runtime_output_rate_name(evo_vo_rate rate)
{
    return (unsigned)rate < EVO_VO_RATE_COUNT ? k_vo_rates[rate].name : "?";
}

/*
 * Research probe. In the 13.60 libSceVideoOut, sceVideoOutIsOutputSupported (0x16630)
 * returns one bit of the HDMI device's supported-mode mask (read through
 * libSceAvSetting sceAvControlGetDeviceInfo(0x7000, ...)): 1 = supported, 0 = not,
 * negative only for a bad handle or argument. These are all the mode words its
 * decoder (0x166c0) maps to a mask bit; anything else answers 0.
 */
void evo_agc_runtime_probe_output_modes(void)
{
    static const uint64_t modes[] = {
        0x1, 0xF, 0x12, 0x14, 0x10a, 0x1000a, 0x1000c, 0x1000f, 0x2000c, 0x2000f,
        0x40001, 0x4000d, 0xd0000005, 0xd000000a, 0xe000000a, 0xe000000d,
        0xf000000a, 0xf000000d, UINT64_C(0xb00040001), UINT64_C(0xb0004000d),
        UINT64_C(0xc00040001), UINT64_C(0xc0004000d),
    };
    if (!g_agc_dev.initialized || g_agc_dev.video_handle < 0) {
        evo_boot_log("vomodes: no video handle");
        return;
    }
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        int32_t rc = sceVideoOutIsOutputSupported(g_agc_dev.video_handle, modes[i], NULL, NULL, 0);
        evo_boot_log("vomodes: mode %#llx -> %d (0x%08x)",
                     (unsigned long long)modes[i], rc, (unsigned)rc);
    }
    evo_vo_resolution_status vres;
    memset(&vres, 0, sizeof(vres));
    int32_t vrc = sceVideoOutGetResolutionStatus(g_agc_dev.video_handle, &vres);
    evo_boot_log("vomodes: resolution status rc=%d full=%ux%u pane=%ux%u refresh_id=%llu",
                 vrc, vres.full_width, vres.full_height, vres.pane_width, vres.pane_height,
                 (unsigned long long)vres.refresh_rate);
}

int evo_agc_runtime_set_output_rate(evo_vo_rate rate)
{
    if (!g_agc_dev.initialized || g_agc_dev.video_handle < 0 || (unsigned)rate >= EVO_VO_RATE_COUNT)
        return -1;

    if (rate == g_agc_dev.output_rate)
        return 0;

    if (!evo_agc_runtime_supports_output_rate(rate)) {
        evo_boot_log("agc: output %s refused earlier - not retried", k_vo_rates[rate].name);
        return -1;
    }

    evo_boot_log("agc: switching output mode %s -> %s (mode %#llx)",
                 k_vo_rates[g_agc_dev.output_rate].name, k_vo_rates[rate].name,
                 (unsigned long long)k_vo_rates[rate].mode);

    const int64_t switch_t0 = agc_now_us();
    agc_wait_gpu_idle(200);

    /*
     * The plain call reaches only the default and 119.88 Hz modes from a
     * game-slot app: 23.976 / 24 / 50 Hz come back 0x8029001e on 12.70, and
     * the Blu-ray player's ConfigureOutputEx route needs system-app rights
     * (docs/hardware/refresh-rate-modes.md). Tried once, then not again.
     */
    int32_t rc = sceVideoOutConfigureOutput(g_agc_dev.video_handle, k_vo_rates[rate].mode, NULL, NULL, 0);
    evo_boot_log("agc: sceVideoOutConfigureOutput rc=%d (0x%08x)", rc, (unsigned)rc);
    if (rc == 0) {
        agc_mode_switch_note(k_vo_rates[rate].name, switch_t0);
    } else if (rate != EVO_VO_RATE_DEFAULT) {
        g_agc_dev.rate_supported &= ~(1u << rate);
        evo_boot_log("agc: %s refused - not retried this session", k_vo_rates[rate].name);
    }

    evo_vo_resolution_status vres;
    memset(&vres, 0, sizeof(vres));
    int32_t vrc = sceVideoOutGetResolutionStatus(g_agc_dev.video_handle, &vres);

    evo_vo_output_status vout;
    memset(&vout, 0, sizeof(vout));
    int32_t vorc = sceVideoOutGetOutputStatus(g_agc_dev.video_handle, &vout);

    evo_boot_log("agc post-config: res_rc=%d full=%ux%u pane=%ux%u refresh_id=%llu | out_rc=%d dynamic_range=%u refresh=%llu",
                 vrc, vres.full_width, vres.full_height, vres.pane_width, vres.pane_height,
                 (unsigned long long)vres.refresh_rate,
                 vorc, vout.dynamic_range, (unsigned long long)vout.refresh_rate);

    if (rc == 0) {
        g_agc_dev.output_rate = rate;
        g_agc_dev.is_120hz = (rate == EVO_VO_RATE_119_88) ? 1 : 0;
        g_agc_dev.current_refresh_rate = (int)(vres.refresh_rate != 0 ? vres.refresh_rate : vout.refresh_rate);
    }

    int new_w = (vrc == 0 && vres.full_width > 0) ? (int)vres.full_width : g_agc_dev.width;
    int new_h = (vrc == 0 && vres.full_height > 0) ? (int)vres.full_height : g_agc_dev.height;
    if (new_w > 0 && new_h > 0 && (new_w != g_agc_dev.width || new_h != g_agc_dev.height)) {
        if (new_w <= EVO_AGC_MAX_RENDER_W && new_h <= EVO_AGC_MAX_RENDER_H) {
            evo_boot_log("agc: display resolution changed to %dx%d, updating scanout", new_w, new_h);
            sceVideoOutUnregisterBuffers(g_agc_dev.video_handle, 0);
            (void)evo_agc_apply_render_size(g_agc_dev.agc_defaults, new_w, new_h);

            evo_video_buffer_t video_buffers[2] = {
                {g_agc_dev.scanout_buffers[0], NULL, NULL, NULL},
                {g_agc_dev.scanout_buffers[1], NULL, NULL, NULL},
            };
            evo_video_attribute_t attr;
            memset(&attr, 0, sizeof(attr));
            uint64_t vfmt = g_agc_dev.is_hdr ? EVO_AGC_VIDEO_FORMAT_HDR : EVO_AGC_VIDEO_FORMAT_SDR;
            sceVideoOutSetBufferAttribute2(&attr, vfmt, 0,
                                           (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height,
                                           0, 0, 0);
            int reg_rc = sceVideoOutRegisterBuffers2(g_agc_dev.video_handle, 0, 0,
                                                    video_buffers, 2, &attr, 0, NULL);
            evo_boot_log("agc: re-register buffers rc=%d", reg_rc);
        }
    }

    evo_boot_log_flush();
    return rc;
}


/*
 * Stage one plane where the GPU can read it.
 *
 * `cache_slot` (0 = Y, 1 = U/UV, 2 = V) keys a one-entry memo of the last
 * staged copy. A frame slower than the panel is now blitted into both scanout
 * buffers (see evo_agc_runtime_video_slot_stale), and without the memo the
 * second blit re-copied the whole plane - 3.1 MB at 1080p, 12.4 MB at 4K.
 * A transient-ring slice stays intact until its slot is reopened, which is
 * EVO_AGC_FRAME_SLOTS frames later, so a copy is safe to reuse for one more
 * frame. The native decoder's own buffers skip all of this via `is_direct`.
 */
static int stage_plane(evo_agc_transient_ring_t *ring, uint32_t slot,
                       const uint8_t *src, int src_pitch,
                       uint32_t width, uint32_t height, uint32_t bpp,
                       int is_direct, int cache_slot, int64_t pts_us,
                       uint32_t *out_pitch, uint64_t *out_gpu)
{
    if (!ring || !src || src_pitch <= 0 || width == 0 || height == 0 || bpp == 0) {
        if (out_pitch) *out_pitch = 0;
        if (out_gpu) *out_gpu = 0;
        return -1;
    }

    uint32_t row_bytes = width * bpp;
    if ((uint32_t)src_pitch < row_bytes) {
        if (out_pitch) *out_pitch = 0;
        if (out_gpu) *out_gpu = 0;
        return -1;
    }

    uint32_t pitch = (row_bytes + 255u) & ~255u;

    if (is_direct && ((uintptr_t)src & 255u) == 0u && ((uint32_t)src_pitch & 255u) == 0u) {
        *out_pitch = (uint32_t)src_pitch;
        *out_gpu = (uint64_t)(uintptr_t)src;
        return 0;
    }

    const int cacheable = (cache_slot >= 0 && cache_slot < 3 && pts_us != INT64_MIN);
    if (cacheable) {
        const typeof(g_agc_dev.stage_cache[0]) *c = &g_agc_dev.stage_cache[cache_slot];
        if (c->valid && !c->planar_rg16 && c->src == src && c->src_pitch == src_pitch &&
            c->width == width && c->height == height && c->bpp == bpp &&
            c->pts_us == pts_us &&
            (g_agc_dev.frame_counter - c->frame_staged) < 2u) {
            *out_pitch = c->gpu_pitch;
            *out_gpu = c->gpu_addr;
            return 0;
        }
    }

    size_t total_bytes = (size_t)pitch * (size_t)height;
    evo_agc_transient_slice_t slice;
    if (evo_agc_transient_ring_alloc(ring, slot, total_bytes, 256, &slice) != EVO_AGC_TRANSIENT_OK) {
        *out_pitch = pitch;
        *out_gpu = 0;
        return -1;
    }

    stream_copy_rows((uint8_t *)slice.cpu, pitch, src, (size_t)src_pitch,
                     row_bytes, height);

    if (cacheable) {
        typeof(g_agc_dev.stage_cache[0]) *c = &g_agc_dev.stage_cache[cache_slot];
        c->src = src;
        c->src_pitch = src_pitch;
        c->planar_rg16 = 0;
        c->width = width;
        c->height = height;
        c->bpp = bpp;
        c->pts_us = pts_us;
        c->frame_staged = g_agc_dev.frame_counter;
        c->gpu_pitch = pitch;
        c->gpu_addr = slice.gpu_addr;
        c->valid = 1;
    }

    *out_pitch = pitch;
    *out_gpu = slice.gpu_addr;
    return 0;
}

static int stage_planar_uv(evo_agc_transient_ring_t *ring, uint32_t slot, int ten_bit,
                                   const uint8_t *u, int u_pitch,
                                   const uint8_t *v, int v_pitch,
                                   uint32_t cw2, uint32_t ch2, int64_t pts_us,
                                   uint32_t *out_pitch, uint64_t *out_gpu)
{
    if (!ring || !u || !v || u_pitch <= 0 || v_pitch <= 0 || cw2 == 0 || ch2 == 0) {
        if (out_pitch) *out_pitch = 0;
        if (out_gpu) *out_gpu = 0;
        return -1;
    }

    const uint32_t plane_bytes = cw2 * (ten_bit ? 2u : 1u);
    uint32_t row_bytes = plane_bytes * 2u;
    if ((uint32_t)u_pitch < plane_bytes || (uint32_t)v_pitch < plane_bytes) {
        if (out_pitch) *out_pitch = 0;
        if (out_gpu) *out_gpu = 0;
        return -1;
    }

    /* Only 10-bit planar frames use RG16. Slot 1 also holds ordinary U
     * and interleaved UV, including P010 with the same bytes per pixel. */
    typeof(g_agc_dev.stage_cache[0]) *c = &g_agc_dev.stage_cache[1];
    if (ten_bit && pts_us != INT64_MIN && c->valid && c->planar_rg16 &&
        c->src == u && c->src_pitch == u_pitch &&
        c->src2 == v && c->src2_pitch == v_pitch &&
        c->width == cw2 && c->height == ch2 && c->pts_us == pts_us &&
        (g_agc_dev.frame_counter - c->frame_staged) < 2u) {
        if (out_pitch) *out_pitch = c->gpu_pitch;
        if (out_gpu) *out_gpu = c->gpu_addr;
        return 0;
    }

    uint32_t pitch = (row_bytes + 255u) & ~255u;
    size_t total_bytes = (size_t)pitch * (size_t)ch2;

    evo_agc_transient_slice_t slice;
    if (evo_agc_transient_ring_alloc(ring, slot, total_bytes, 256, &slice) != EVO_AGC_TRANSIENT_OK) {
        if (out_pitch) *out_pitch = pitch;
        if (out_gpu) *out_gpu = 0;
        return -1;
    }

    if (!ten_bit) {
        /* This RG8 stage overwrites slot 1: drop its cache entry. */
        c->valid = 0;
        evo_pack_uv8(slice.cpu, pitch, u, u_pitch, v, v_pitch, cw2, ch2);
        evo_agc_runtime_cache_flush(slice.cpu, total_bytes);
        *out_pitch = pitch;
        *out_gpu = slice.gpu_addr;
        return 0;
    }

    /* Interleave straight into the GPU buffer with non-temporal stores - at
     * 4K HDR this plane is 8.3 MB a frame, and the clflush walk it used to
     * need afterwards cost about as much again. */
    uint8_t *dst = (uint8_t *)slice.cpu;
    const int nt = nt_stores_enabled() && ((uintptr_t)dst & 15u) == 0u &&
                   (pitch & 15u) == 0u;
    for (uint32_t r = 0; r < ch2; ++r) {
        const uint8_t *src_u = u + (size_t)r * (size_t)u_pitch;
        const uint8_t *src_v = v + (size_t)r * (size_t)v_pitch;
        uint8_t *dst_row = dst + (size_t)r * pitch;
        const uint32_t vec = pack_uv_rg16_row(dst_row, src_u, src_v, cw2, nt);
        if (nt && vec < cw2)
            evo_agc_runtime_cache_flush(dst_row + vec * 4u, (size_t)(cw2 - vec) * 4u);
    }
    if (nt)
        _mm_sfence();
    else
        evo_agc_runtime_cache_flush(slice.cpu, total_bytes);

    if (pts_us != INT64_MIN) {
        c->planar_rg16 = 1;
        c->src = u;
        c->src_pitch = u_pitch;
        c->src2 = v;
        c->src2_pitch = v_pitch;
        c->width = cw2;
        c->height = ch2;
        c->bpp = 4u;
        c->pts_us = pts_us;
        c->frame_staged = g_agc_dev.frame_counter;
        c->gpu_pitch = pitch;
        c->gpu_addr = slice.gpu_addr;
        c->valid = 1;
    }

    if (out_pitch) *out_pitch = pitch;
    if (out_gpu) *out_gpu = slice.gpu_addr;
    return 0;
}

/*
 * Composite the CPU-rasterised OSD over whatever is already in the frame.
 *
 * main.c rasterises the playback OSD into gl_scratch and hands it to
 * evo_gl_composite_bgra(). In --agc builds that symbol resolves to the no-op in
 * evo_gl_context_stub.c, so the OSD was rendered every frame and then thrown
 * away - video played with no scrub bar, no subtitles, no HUD. The stub now
 * forwards here.
 *
 * `fb` is 0xAABBGGRR, which little-endian is the byte order R,G,B,A - exactly
 * what the texture descriptor's XYZW selects expect, so no swizzle is needed.
 * Alpha is premultiplied, hence BLEND_PREMULTIPLIED.
 *
 * `upload` is main.c's "the OSD actually changed" hint: the 8 MB copy is skipped
 * when it has not, and the previous contents are drawn again.
 */
void evo_agc_composite_bgra(const uint32_t *fb, int w, int h, int upload)
{
    if (!g_agc_dev.initialized || !fb || w <= 0 || h <= 0 ||
        !g_agc_dev.composite_pixels || !g_agc_dev.frame_active)
        return;
    if (w > g_agc_dev.width || h > g_agc_dev.height)
        return;

    const uint32_t pitch = g_agc_dev.composite_pitch;
    if (upload) {
        stream_copy_rows(g_agc_dev.composite_pixels, pitch,
                         (const uint8_t *)fb, (size_t)w * 4u,
                         (size_t)w * 4u, (uint32_t)h);
    }

    evo_agc_transient_ring_t *ring = &g_agc_dev.transient_ring;
    const uint32_t slot = g_agc_dev.current_slot;

    /* Full-screen quad in pixel space, white vertex colour so the texture
     * passes through untinted. */
    struct { float x, y; uint32_t rgba; float u, v; } *quad =
        (void *)g_agc_dev.composite_quad;
    quad[0] = (typeof(*quad)){0.0f,        0.0f,        0xffffffffu, 0.0f, 0.0f};
    quad[1] = (typeof(*quad)){(float)w,    0.0f,        0xffffffffu, 1.0f, 0.0f};
    quad[2] = (typeof(*quad)){0.0f,        (float)h,    0xffffffffu, 0.0f, 1.0f};
    quad[3] = (typeof(*quad)){(float)w,    (float)h,    0xffffffffu, 1.0f, 1.0f};
    evo_agc_runtime_cache_flush(quad, 4 * 20);

    evo_agc_transient_slice_t cons, cons_d, vsh, tex_d;
    if (evo_agc_transient_ring_alloc(ring, slot, 80, 16, &cons) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, 16, 16, &cons_d) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, 16, 16, &vsh) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, 48, 16, &tex_d) != EVO_AGC_TRANSIENT_OK) {
        g_agc_dev.ring_alloc_fail++;
        return;
    }

    float *m = (float *)cons.cpu;                 /* pixel space -> NDC */
    memset(m, 0, 80);
    m[0]  =  2.0f / (float)g_agc_dev.width;
    m[5]  = -2.0f / (float)g_agc_dev.height;
    m[10] =  1.0f;
    m[12] = -1.0f;
    m[13] =  1.0f;
    m[15] =  1.0f;

    evo_agc_build_constant_vsharp((uint32_t *)cons_d.cpu, cons.gpu_addr, 80);
    evo_agc_build_vsharp((uint32_t *)vsh.cpu,
                         (uint64_t)(uintptr_t)g_agc_dev.composite_quad, 20, 4);
    if (evo_agc_build_tsharp_rgba8((uint32_t *)tex_d.cpu,
                                   (uint64_t)(uintptr_t)g_agc_dev.composite_pixels,
                                   (uint32_t)w, (uint32_t)h, pitch) != 0) {
        g_agc_dev.tex_alloc_fail++;
        return;
    }
    evo_agc_build_ssharp((uint32_t *)tex_d.cpu + 8, 1 /* clamp */, 0 /* point */);

    g_agc_dev.bound_pipeline = -1;                /* video pipeline was bound */
    evo_agc_runtime_bind_pipeline(EVO_AGC_PIPE_UI);
    evo_agc_runtime_set_blend(EVO_AGC_BLEND_PREMULTIPLIED);
    evo_agc_writer_set_scissor(&g_agc_dev.current_cb, alloc_transient_cx(2), 0, 0,
                               (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height);
    g_agc_dev.scissor_x = 0;
    g_agc_dev.scissor_y = 0;
    g_agc_dev.scissor_w = g_agc_dev.width;
    g_agc_dev.scissor_h = g_agc_dev.height;

    const evo_agc_user_data_layout_t ud =
        evo_agc_runtime_get_user_data_layout(EVO_AGC_PIPE_UI);
    if (!ud.vs_count || ud.vs_const_table_dword < 0 ||
        ud.vs_vertex_table_dword < 0 || ud.ps_texture_table_dword < 0 ||
        ud.vs_count > 16 || ud.ps_count > 16)
        return;

    uint32_t vs_user[16] = {0};
    vs_user[ud.vs_const_table_dword]  = (uint32_t)cons_d.gpu_addr;
    vs_user[ud.vs_vertex_table_dword] = (uint32_t)vsh.gpu_addr;
    evo_agc_writer_set_user_data_gs(&g_agc_dev.current_cb, vs_user, ud.vs_count);

    uint32_t ps_user[16] = {0};
    ps_user[ud.ps_texture_table_dword] = (uint32_t)tex_d.gpu_addr;
    evo_agc_writer_set_user_data_ps(&g_agc_dev.current_cb, ps_user, ud.ps_count);

    evo_agc_writer_draw_index(&g_agc_dev.current_cb, 6, g_agc_dev.quad_indices);
    evo_agc_runtime_note_draw();
}

/* =========================================================================
 * #103 upscaler
 *
 * Off is the single pass below: YUV -> RGB, bilinear, straight into the
 * scanout. With an upscaler on, and a source smaller than the image on the
 * panel, the YUV pass instead renders at SOURCE size into scratch surface L0,
 * and the chain draws the upscaled picture into the scanout:
 *
 *   Sharp   L0 -EASU-> E (visible image size) -RCAS-> scanout
 *   AI (S)  L0 -conv0..3-> F (RGBA16F, ping-pong) ; L0 + F -final-> scanout
 *   AI (M)  L0 -conv0..6-> F, and after each conv acc_k = acc_{k-1} +
 *           W_k * crelu(f_k) into A (ping-pong) ; L0 + A -final-> scanout
 *
 * The chain writes only the visible image rectangle - the same pixels the
 * Off quad covers - with the Fit/Fill/Stretch scale folded into that rect and
 * the source UV sub-rect it shows, so letterbox bars behave exactly as before.
 *
 * Scratch surfaces are a dedicated lazily-allocated block, not the layer
 * pool: a layer is CPU-cleared on acquire, and doing that to a surface the
 * GPU is still upscaling the previous frame from would corrupt one or the
 * other. Like every colour target setup_color_target() builds, they are
 * rendered 64KB_R_X TILED, so they are sampled back with a tiled T#
 * (evo_agc_build_tsharp_render_target) sized to the exact target - a linear
 * T# reads them as scrambled blocks, which was the first hardware run.
 *
 * Passes are separated by evo_agc_flush_color_target(): RELEASE_MEM event 45
 * with GCR 0xC = CB flush + GLV/GL1 invalidate, the same barrier the backdrop
 * blur used between its H and V passes.
 * ========================================================================= */

#define EVO_AGC_UP_SURFACES   7
#define EVO_AGC_UP_EXT_SURFACES 8   /* Anime4K UL only */
/* 36 MB: colour targets are 64KB_R_X tiled, so a 4K RGBA8 image takes
 * 30 x 17 blocks of 64 KB = 33.4 MB, not its 31.6 MB linear size. */
#define EVO_AGC_UP_SLOT_BYTES UINT64_C(0x02400000)
enum {
    UP_SLOT_L0 = 0, UP_SLOT_E = 1, UP_SLOT_F0 = 1, UP_SLOT_A0 = 3,
    /* UL: two sets of 3 feature maps, two sets of 3 accumulators. Slots 7+
     * live in the second block. */
    UP_SLOT_UL_F = 1, UP_SLOT_UL_A = 7,
    /* #105 frame interpolation. All of it lives in the EXTENDED block: the
     * motion vectors have to survive from the frame that computes them until
     * the last vsync that presents the pair, and Anime4K Standard/Large use
     * block 0 slots 1..4 as feature maps - which is where the vectors used to
     * sit, so with an AI upscaler on the field was overwritten between
     * presents. Anime4K UL is the one mode that reaches into block 1, and it
     * steps down to Large while smoothing is on (see agc_upscale_plan). */
    UP_SLOT_INTERP_A = 7,   UP_SLOT_INTERP_B = 8,
    UP_SLOT_INTERP_MV0 = 9, UP_SLOT_INTERP_MV1 = 10,
    UP_SLOT_INTERP_PYR = 11,
    /* AI RESTORE's output (the restored source, RGBA16F), read by the AI
     * network in place of L0. S and M leave block 0's slot 5 free; UL fills
     * slots 1-12, so it uses slot 13 in block 1 (smoothing, the other user of
     * block 1, already steps UL down to Large). */
    UP_SLOT_R = 5, UP_SLOT_R_UL = 13,
};
_Static_assert(UP_SLOT_R < EVO_AGC_UP_SURFACES && UP_SLOT_R > UP_SLOT_A0 + 1,
               "AI RESTORE's slot must be a block 0 slot S and M leave free");
_Static_assert(UP_SLOT_R_UL >= UP_SLOT_UL_A + 6 &&
               UP_SLOT_R_UL < EVO_AGC_UP_SURFACES + EVO_AGC_UP_EXT_SURFACES,
               "AI RESTORE's UL slot must be a block 1 slot past UL's accumulators");
_Static_assert(UP_SLOT_INTERP_A >= EVO_AGC_UP_SURFACES,
               "#105 interpolation surfaces must sit past block 0, which the upscalers use");
_Static_assert(UP_SLOT_INTERP_PYR < EVO_AGC_UP_SURFACES + EVO_AGC_UP_EXT_SURFACES,
               "#105 interpolation surfaces run off the end of the extended block");

/* Whole-frame GPU time (submit -> retire) of an upscaled frame. A 60 fps
 * frame has 16.7 ms; leave room for the UI, the flip and poll granularity. */
#define EVO_AGC_UP_BUDGET_US  12000u
#define EVO_AGC_UP_WINDOW     120u

typedef struct {
    uint64_t addr;
    uint32_t width, height;   /* rendered extent */
    int      fp16;
    int      scanout;
} agc_up_surface_t;

typedef struct {
    uint64_t addr;
    uint32_t width, height;
    int      fp16;
    int      bilinear;
} agc_up_tex_t;

typedef struct {
    int      mode;                        /* SHARP or AI, after every fallback */
    int      net;                         /* AI: 0 = S, 1 = M, 2 = UL */
    uint32_t src_w, src_h;
    int      x0, y0, x1, y1;              /* visible image rect on the scanout */
    float    uv[4];                       /* source UV origin + extent shown there */
    int      restore;                     /* AI: Anime4K Restore M into the R slot first */
    int      deep;                        /* 10-bit / HDR source: L0 and E are RGBA16F */
} agc_up_plan_t;

/* current_layer_target while a scratch surface is bound, so the next
 * evo_agc_set_layer_target() always re-emits its target. */
static const evo_agc_layer_surface_t s_up_target_sentinel;


static agc_up_surface_t up_surface(int slot, uint32_t w, uint32_t h, int fp16)
{
    agc_up_surface_t t;
    memset(&t, 0, sizeof(t));
    const int blk = slot >= EVO_AGC_UP_SURFACES;
    t.addr = (uint64_t)(uintptr_t)g_agc_dev.up.mem_base[blk] +
             (uint64_t)(slot - (blk ? EVO_AGC_UP_SURFACES : 0)) * EVO_AGC_UP_SLOT_BYTES;
    t.width = w;
    t.height = h;
    t.fp16 = fp16;
    return t;
}

/* Tiled footprint: 64 KB blocks of 128x128 pixels at 4 bpp, 128x64 at 8. */
static int up_fits_slots(uint32_t w, uint32_t h, uint32_t bpp, uint32_t slots)
{
    const uint32_t bh = bpp == 8u ? 64u : 128u;
    const uint64_t blocks = (uint64_t)((w + 127u) / 128u) * ((h + bh - 1u) / bh);
    return blocks * 0x10000u <= slots * EVO_AGC_UP_SLOT_BYTES;
}

static int up_fits(uint32_t w, uint32_t h, uint32_t bpp)
{
    return up_fits_slots(w, h, bpp, 1u);
}

static agc_up_tex_t up_tex(const agc_up_surface_t *s, int bilinear)
{
    agc_up_tex_t t = { s->addr, s->width, s->height, s->fp16, bilinear };
    return t;
}

/* Direct memory on first use rather than at boot: the upscaler defaults to
 * Off and most sessions never need it. Block 0 (180 MB) serves every mode,
 * block 1 (288 MB) only Anime4K UL. One attempt per block. */
static int agc_upscale_alloc(int blk)
{
    if (g_agc_dev.up.alloc_state[blk])
        return g_agc_dev.up.alloc_state[blk] > 0 ? 0 : -1;

    const size_t bytes = (size_t)(blk ? EVO_AGC_UP_EXT_SURFACES : EVO_AGC_UP_SURFACES) *
                         EVO_AGC_UP_SLOT_BYTES;
    int64_t off = -1;
    void *va = NULL;
    int rc = sceKernelAllocateDirectMemory(0, (off_t)16 * 1024 * 1024 * 1024ULL, bytes,
                                           EVO_AGC_DIRECT_MEM_ALIGN,
                                           EVO_AGC_DIRECT_MEM_TYPE, &off);
    if (rc == 0 && off >= 0) {
        rc = sceKernelMapDirectMemory(&va, bytes, EVO_AGC_MAP_PROTECTION, 0, off,
                                      EVO_AGC_DIRECT_MEM_ALIGN);
        if (rc != 0 || !va) {
            sceKernelReleaseDirectMemory(off, bytes);
            va = NULL;
        }
    }
    if (!va) {
        g_agc_dev.up.alloc_state[blk] = -1;
        evo_boot_log("agc upscale: scratch block %d alloc of %zu MB FAILED rc=%#x; %s",
                     blk, bytes >> 20, (unsigned)rc,
                     blk ? "AI Maximum unavailable" : "upscaler off");
        return -1;
    }
    g_agc_dev.up.mem_offset[blk] = off;
    g_agc_dev.up.mem_base[blk] = (uint8_t *)va;
    g_agc_dev.up.alloc_state[blk] = 1;
    evo_boot_log("agc upscale: %zu MB scratch block %d at %p (%zu x %llu MB)",
                 bytes >> 20, blk, va, bytes / EVO_AGC_UP_SLOT_BYTES,
                 (unsigned long long)(EVO_AGC_UP_SLOT_BYTES >> 20));
    return 0;
}

/* Called from shutdown after the GPU drain. */
static void agc_upscale_release(void)
{
    g_agc_dev.up.net_valid = 0;
    for (int blk = 0; blk < 2; ++blk) {
        const size_t bytes = (size_t)(blk ? EVO_AGC_UP_EXT_SURFACES : EVO_AGC_UP_SURFACES) *
                             EVO_AGC_UP_SLOT_BYTES;
        if (g_agc_dev.up.mem_base[blk]) {
            sceKernelMunmap(g_agc_dev.up.mem_base[blk], bytes);
            g_agc_dev.up.mem_base[blk] = NULL;
        }
        if (g_agc_dev.up.mem_offset[blk] >= 0) {
            sceKernelReleaseDirectMemory(g_agc_dev.up.mem_offset[blk], bytes);
            g_agc_dev.up.mem_offset[blk] = -1;
        }
        g_agc_dev.up.alloc_state[blk] = 0;
    }
}

static void up_viewport_scissor(int x, int y, int w, int h, int lim_w, int lim_h)
{
    evo_agc_writer_set_viewport(&g_agc_dev.current_cb, alloc_transient_cx(12),
                                (float)x, (float)y, (float)w, (float)h);
    int l = x < 0 ? 0 : x, t = y < 0 ? 0 : y;
    int r = x + w > lim_w ? lim_w : x + w, b = y + h > lim_h ? lim_h : y + h;
    evo_agc_writer_set_scissor(&g_agc_dev.current_cb, alloc_transient_cx(2),
                               (uint32_t)l, (uint32_t)t, (uint32_t)r, (uint32_t)b);
    g_agc_dev.scissor_x = l;
    g_agc_dev.scissor_y = t;
    g_agc_dev.scissor_w = r - l;
    g_agc_dev.scissor_h = b - t;
}

/* Point MRT0 at `t` and the viewport at (x, y, w, h) inside it. A scratch
 * target's registers are built per call into the transient ring, because its
 * size follows the source; the scanout reuses its prebuilt block. */
static int agc_up_bind_target(const agc_up_surface_t *t, int x, int y, int w, int h)
{
    if (t->scanout) {
        evo_agc_writer_set_target(&g_agc_dev.current_cb,
                                  g_agc_dev.gpu_regs->color_targets[g_agc_dev.active_backbuffer],
                                  16);
        g_agc_dev.current_layer_target = NULL;
        up_viewport_scissor(x, y, w, h, g_agc_dev.width, g_agc_dev.height);
        return 0;
    }
    SceAgcRegister *mrt = alloc_transient_cx(16);
    if (!mrt || !g_agc_dev.agc_defaults ||
        setup_color_target(mrt, g_agc_dev.agc_defaults, (void *)(uintptr_t)t->addr,
                           t->width, t->height, 0) != 0) {
        g_agc_dev.ring_alloc_fail++;
        return -1;
    }
    if (t->fp16) {
        /* CB_COLOR0_INFO: FORMAT = COLOR_16_16_16_16 (12), NUMBER_TYPE = FLOAT
         * (7), ROUND_MODE = 1 and no BLEND_CLAMP, as Mesa programs a float
         * target. setup_color_target wrote the 8_8_8_8 UNORM encoding. */
        mrt[2].value = (mrt[2].value & ~(0x7cu | 0x700u | 0x8000u)) |
                       (12u << 2) | (7u << 8) | 0x40000u;
    }
    evo_agc_writer_set_target(&g_agc_dev.current_cb, mrt, 16);
    g_agc_dev.current_layer_target = &s_up_target_sentinel;
    up_viewport_scissor(x, y, w, h, (int)t->width, (int)t->height);
    return 0;
}

/*
 * Between two passes, the second reading what the first wrote.
 *
 * The plain barrier (evo_agc_flush_color_target) is a RELEASE_MEM that
 * schedules a CB flush at end-of-pipe but makes the command processor wait
 * for nothing, so the next draw can start sampling before the previous one
 * has finished. #123's FSRCNNX showed it as scattered black tiles; Anime4K's
 * residual chains hide it. With strong_bar set (and the probe passed) the
 * barrier is: CB flush, then a RELEASE_MEM that writes a fresh value to a
 * label once everything before it has retired and GL2 is written back, then
 * WAIT_REG_MEM on that value - the canonical render-target-to-texture sync.
 */
/* /mnt/usb0/evo_fx_plain_barrier: FSRCNNX keeps the plain barrier, for an
 * A/B of the same frame. Read once per session. */
static int agc_fx_plain_barrier(void)
{
    static int s_plain = -1;
    if (s_plain < 0) {
        /* fopen, like the interp flags below: access() did not see this file
         * from the render thread on the console (2026-11-28). */
        FILE *f = fopen("/mnt/usb0/evo_fx_plain_barrier", "r");
        s_plain = f != NULL;
        if (f)
            fclose(f);
    }
    return s_plain;
}

static void agc_up_barrier(void)
{
    if (!g_agc_dev.up.strong_bar || g_agc_dev.up.bar_state <= 0 || !g_agc_dev.up.bar_label) {
        evo_agc_flush_color_target();
        return;
    }
    if (++g_agc_dev.up.bar_value == 0u)
        g_agc_dev.up.bar_value = 1u;
    const uint64_t label = (uint64_t)(uintptr_t)g_agc_dev.up.bar_label;
    evo_agc_writer_flush_color_target(&g_agc_dev.current_cb);
    evo_agc_writer_release_mem(&g_agc_dev.current_cb, label, g_agc_dev.up.bar_value);
    evo_agc_writer_wait_label(&g_agc_dev.current_cb, label, g_agc_dev.up.bar_value);
}

/* One fullscreen pass of an upscale or interpolation pipe: shares the vertex stage
 * (vec4 source-UV rect plus optional vec4 params) and reads `n`
 * combined textures from one fragment table. */
static int agc_up_pass_params(int pipe_id, const agc_up_surface_t *dst,
                              int x, int y, int w, int h, const float uv[4],
                              const float params[4],
                              const agc_up_tex_t *tex, int n)
{
    SceAgcCommandBuffer *cb = &g_agc_dev.current_cb;
    evo_agc_transient_ring_t *ring = &g_agc_dev.transient_ring;
    const uint32_t slot = g_agc_dev.current_slot;

    if (!g_agc_dev.pipelines[pipe_id].valid)
        return -1;
    const evo_agc_user_data_layout_t ud = evo_agc_runtime_get_user_data_layout(pipe_id);
    if (!ud.vs_count || ud.vs_const_table_dword < 0 || ud.ps_texture_table_dword < 0 ||
        ud.vs_count > 16 || ud.ps_count > 16)
        return -1;

    const size_t cons_bytes = params ? 32u : 16u;
    evo_agc_transient_slice_t cons, vsh, desc;
    if (evo_agc_transient_ring_alloc(ring, slot, cons_bytes, 16, &cons) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, 16, 16, &vsh) != EVO_AGC_TRANSIENT_OK ||
        evo_agc_transient_ring_alloc(ring, slot, (size_t)n * 48u, 16, &desc) != EVO_AGC_TRANSIENT_OK) {
        g_agc_dev.ring_alloc_fail++;
        return -1;
    }
    float cbuf[8] = {0};
    memcpy(cbuf, uv, 16);
    if (params)
        memcpy(cbuf + 4, params, 16);
    memcpy(cons.cpu, cbuf, cons_bytes);
    evo_agc_build_constant_vsharp((uint32_t *)vsh.cpu, cons.gpu_addr, (uint32_t)cons_bytes);

    uint32_t *d = (uint32_t *)desc.cpu;
    memset(d, 0, (size_t)n * 48u);
    for (int i = 0; i < n; ++i) {
        uint32_t *td = d + 12 * i;
        int rc = evo_agc_build_tsharp_render_target(td, tex[i].addr, tex[i].width,
                                                    tex[i].height, tex[i].fp16);
        if (rc != 0) {
            g_agc_dev.tex_alloc_fail++;
            return -1;
        }
        evo_agc_build_ssharp(td + 8, 1, tex[i].bilinear);
    }

    if (agc_up_bind_target(dst, x, y, w, h) != 0)
        return -1;
    evo_agc_runtime_bind_pipeline(pipe_id);
    evo_agc_runtime_set_blend(EVO_AGC_BLEND_NONE);

    uint32_t vs_user[16] = {0};
    vs_user[ud.vs_const_table_dword] = (uint32_t)vsh.gpu_addr;
    evo_agc_writer_set_user_data_gs(cb, vs_user, ud.vs_count);
    uint32_t ps_user[16] = {0};
    ps_user[ud.ps_texture_table_dword] = (uint32_t)desc.gpu_addr;
    evo_agc_writer_set_user_data_ps(cb, ps_user, ud.ps_count);

    evo_agc_writer_draw_index_modifier(cb, 6, g_agc_dev.quad_indices,
                                       g_agc_dev.pipelines[pipe_id].draw_modifier);
    /* The next pass samples what this one wrote. */
    if (!dst->scanout)
        agc_up_barrier();
    return 0;
}

static int agc_up_pass(int pipe_id, const agc_up_surface_t *dst,
                       int x, int y, int w, int h, const float uv[4],
                       const agc_up_tex_t *tex, int n)
{
    return agc_up_pass_params(pipe_id, dst, x, y, w, h, uv, NULL, tex, n);
}

/* Hand the UI back a full-canvas scanout target. */
static void agc_up_restore_scanout(void)
{
    evo_agc_writer_set_target(&g_agc_dev.current_cb,
                              g_agc_dev.gpu_regs->color_targets[g_agc_dev.active_backbuffer], 16);
    g_agc_dev.current_layer_target = NULL;
    up_viewport_scissor(0, 0, g_agc_dev.width, g_agc_dev.height,
                        g_agc_dev.width, g_agc_dev.height);
}

static int up_pipes_valid(int first, int count)
{
    for (int i = 0; i < count; ++i)
        if (!g_agc_dev.pipelines[first + i].valid)
            return 0;
    return 1;
}

static const char *const k_up_mode_name[] = { "Off", "Sharp", "AI" };

/*
 * Decide what this frame gets. `sx`/`sy` are the Off quad's NDC half-extents,
 * so the image covers [W*(1-sx)/2, W*(1+sx)/2] - the plan keeps exactly that
 * footprint. Returns 1 with `pl` filled when the chain should run.
 */
static int agc_upscale_plan(uint32_t src_w, uint32_t src_h, int ten_bit,
                            float sx, float sy, agc_up_plan_t *pl)
{
    int mode = g_agc_dev.up.requested;
    if (mode > g_agc_dev.up.cap)
        mode = g_agc_dev.up.cap;
    const char *reason = NULL;
    int net = 0;
    int restore = 0;

    const float W = (float)g_agc_dev.width, H = (float)g_agc_dev.height;
    const float img_w = sx * W, img_h = sy * H;
    const float ratio = (src_w && src_h)
        ? (img_w / (float)src_w < img_h / (float)src_h ? img_w / (float)src_w
                                                       : img_h / (float)src_h)
        : 0.0f;

    /* Visible part of the image, in whole pixels, and the source UV it shows. */
    const float fx0 = (W - img_w) * 0.5f, fy0 = (H - img_h) * 0.5f;
    int x0 = (int)(fx0 + 0.5f), y0 = (int)(fy0 + 0.5f);
    int x1 = (int)(fx0 + img_w + 0.5f), y1 = (int)(fy0 + img_h + 0.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_agc_dev.width) x1 = g_agc_dev.width;
    if (y1 > g_agc_dev.height) y1 = g_agc_dev.height;

    /* A 10-bit or HDR source keeps its precision in RGBA16F: L0 (8 bytes a
     * pixel) and, for Sharp, E, which at the output size needs slots 1 and 2 -
     * both free in Sharp, where no feature map exists. The networks then run
     * on whatever the YUV pass wrote, PQ code values included, as mpv does. */
    const uint32_t l0_bpp = ten_bit ? 8u : 4u;
    if (mode != EVO_AGC_UPSCALE_OFF) {
        if (ratio <= 1.05f)
            reason = "source >= output";
        else if (x1 <= x0 || y1 <= y0 || !up_fits(src_w, src_h, l0_bpp) ||
                 !up_fits((uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 4u))
            reason = "size";
    }
    /* AI: Anime4K only engages above 1.2x, and needs its feature maps to fit. */
    if (!reason && mode == EVO_AGC_UPSCALE_AI && g_agc_dev.up.net_pref == EVO_AGC_UPNET_LIVE) {
        /* #123 FSRCNNX: its own network, not a size of Anime4K, so it never
         * steps down to another network - it gives way to Sharp. */
        net = 3;
        if (ratio < 1.2f || !up_fits(src_w, src_h, 8u) ||
            !up_pipes_valid(EVO_AGC_PIPE_UP_FX_P0, EVO_AGC_UP_FX_PASSES) ||
            !up_pipes_valid(EVO_AGC_PIPE_UP_FX_FINAL, 1))
            mode = EVO_AGC_UPSCALE_SHARP;
    } else if (!reason && mode == EVO_AGC_UPSCALE_AI) {
        /* Auto follows detection; Standard/Large/Maximum are the Settings
         * override, which is how a PS5 Pro the probe cannot identify still
         * gets the big networks. Each steps down one network when it cannot
         * run: UL -> M -> S. */
        net = g_agc_dev.up.net_pref == EVO_AGC_UPNET_MAXIMUM ? 2
            : g_agc_dev.up.net_pref == EVO_AGC_UPNET_LARGE ? 1
            : g_agc_dev.up.net_pref == EVO_AGC_UPNET_STANDARD ? 0
            : evo_hw_is_ps5_pro();
        if (net > g_agc_dev.up.net_cap)
            net = g_agc_dev.up.net_cap;
        /* #105: Anime4K UL's accumulators are slots 7..12, i.e. the extended
         * block, which is where interpolation keeps Frame A/B, the vectors and
         * the pyramid. Step down to Large (block 0 only) while smoothing is on. */
        if ((g_agc_dev.interp.requested != EVO_AGC_MOTION_SMOOTH_OFF ||
             g_agc_dev.interp.active_plan) && net > 1)   /* #376: LSFG runs without the setting */
            net = 1;
        if (net == 2 && !(up_pipes_valid(EVO_AGC_PIPE_UP_UL_CONV0, EVO_AGC_UP_UL_CONVS) &&
                          up_pipes_valid(EVO_AGC_PIPE_UP_UL_ACC0, EVO_AGC_UP_UL_ACCS) &&
                          up_pipes_valid(EVO_AGC_PIPE_UP_RGB_FINAL, 1) &&
                          agc_upscale_alloc(1) == 0))
            net = 1;
        if (net == 1 && !(up_pipes_valid(EVO_AGC_PIPE_UP_M_CONV0, EVO_AGC_UP_M_CONVS) &&
                          up_pipes_valid(EVO_AGC_PIPE_UP_M_ACC0, EVO_AGC_UP_M_CONVS)))
            net = 0;
        if (ratio < 1.2f || !up_fits(src_w, src_h, 8u) ||
            (net < 2 && !up_pipes_valid(EVO_AGC_PIPE_UP_A4K_FINAL, 1)) ||
            (net == 0 && !up_pipes_valid(EVO_AGC_PIPE_UP_S_CONV0, EVO_AGC_UP_S_CONVS)))
            mode = EVO_AGC_UPSCALE_SHARP;
    }
    if (!reason && mode == EVO_AGC_UPSCALE_SHARP &&
        !(up_pipes_valid(EVO_AGC_PIPE_UP_EASU, 1) && up_pipes_valid(EVO_AGC_PIPE_UP_RCAS, 1)))
        reason = "pipeline missing";
    if (!reason && mode == EVO_AGC_UPSCALE_SHARP && ten_bit &&
        !up_fits_slots((uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 8u, 2u))
        reason = "size";
    if (!reason && mode != EVO_AGC_UPSCALE_OFF && agc_upscale_alloc(0) != 0)
        reason = "no memory";

    if (reason || mode == EVO_AGC_UPSCALE_OFF) {
        g_agc_dev.up.label = mode == EVO_AGC_UPSCALE_OFF ? "Off"
            : !strcmp(reason, "source >= output") ? "Off (source >= output)"
            : "Off (unavailable)";
        mode = EVO_AGC_UPSCALE_OFF;
    } else {
        static const char *const k_net_label[] = { "AI (Standard)", "AI (Large)", "AI (Maximum)",
                                                   "AI (Live action)" };
        static const char *const k_net_rst_label[] = { "AI (Standard) + Restore",
                                                       "AI (Large) + Restore",
                                                       "AI (Maximum) + Restore" };
        if (mode == EVO_AGC_UPSCALE_AI && net != 2 && g_agc_dev.up.bar_state == 0) {
            g_agc_dev.up.bar_state =
                evo_agc_writer_wait_probe((uint64_t)(uintptr_t)g_agc_dev.up.bar_label) ? 1 : -1;
        }
        /* Restore is an Anime4K stage: Live action (FSRCNNX) fills block 0
         * slots 1-6, R included, and is made for real footage. */
        restore = mode == EVO_AGC_UPSCALE_AI && net < 3 && g_agc_dev.up.restore_req &&
                  g_agc_dev.up.restore_cap &&
                  up_pipes_valid(EVO_AGC_PIPE_UP_RST_CONV0, EVO_AGC_UP_M_CONVS) &&
                  up_pipes_valid(EVO_AGC_PIPE_UP_RST_ACC0, EVO_AGC_UP_M_CONVS) &&
                  up_pipes_valid(EVO_AGC_PIPE_UP_RST_FINAL, 1) &&
                  (net < 2 || agc_upscale_alloc(1) == 0);
        g_agc_dev.up.label = mode != EVO_AGC_UPSCALE_AI ? "Sharp"
                           : restore ? k_net_rst_label[net] : k_net_label[net];
    }
    g_agc_dev.up.restore_on = restore;

    /* Log a change of plan once, not per frame. */
    const int key[7] = { g_agc_dev.up.requested, mode, net, (int)src_w, (int)src_h,
                         x1 - x0, restore };
    if (memcmp(key, g_agc_dev.up.last_key, sizeof(key)) != 0) {
        memcpy(g_agc_dev.up.last_key, key, sizeof(key));
        if (g_agc_dev.up.requested != EVO_AGC_UPSCALE_OFF) {
            if (reason)
                evo_boot_log("agc upscale: bypass requested=%s reason=%s src=%ux%u "
                             "img=%dx%d ten_bit=%d",
                             k_up_mode_name[g_agc_dev.up.requested], reason,
                             src_w, src_h, (int)img_w, (int)img_h, ten_bit);
            else
                evo_boot_log("agc upscale: mode=%s net=%s%s src=%ux%u -> rect=%d,%d %dx%d "
                             "(image %dx%d, %.2fx) cap=%s",
                             k_up_mode_name[mode], /* NOSONAR: mode is one of the 3 EVO_AGC_UPSCALE_* values */
                             mode != EVO_AGC_UPSCALE_AI ? "fsr1"
                             : net == 3 ? (g_agc_dev.up.bar_state > 0 && !agc_fx_plain_barrier()
                                               ? "fsrcnnx (wait barrier)"
                                               : "fsrcnnx (plain barrier)")
                             : net == 2 ? "anime4k-UL" : net ? "anime4k-M" : "anime4k-S",
                             restore ? " + restore-M" : "",
                             src_w, src_h, x0, y0, x1 - x0, y1 - y0,
                             (int)img_w, (int)img_h, (double)ratio,
                             k_up_mode_name[g_agc_dev.up.cap]);
        }
    }
    if (mode == EVO_AGC_UPSCALE_OFF)
        return 0;

    pl->mode = mode;
    pl->net = net;
    pl->restore = restore;
    pl->deep = ten_bit;
    pl->src_w = src_w;
    pl->src_h = src_h;
    pl->x0 = x0; pl->y0 = y0; pl->x1 = x1; pl->y1 = y1;
    pl->uv[0] = ((float)x0 - fx0) / img_w;
    pl->uv[1] = ((float)y0 - fy0) / img_h;
    pl->uv[2] = (float)(x1 - x0) / img_w;
    pl->uv[3] = (float)(y1 - y0) / img_h;
    return 1;
}

/* Anime4K UL: every layer is 3 RGBA16F textures (12 channels), each output
 * texture its own pass reading the whole previous layer. The 1x1 conv that
 * ends the network produces 3 textures - the residual for R, G and B - and is
 * run as accumulate passes for each layer it reads (2..6), per output. */
static int agc_upscale_run_ul(const agc_up_plan_t *pl, const agc_up_tex_t *l0_tex,
                              const agc_up_surface_t *scan, int reuse)
{
    static const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    enum { W = EVO_AGC_UP_UL_WIDTH };
    const uint32_t sw = pl->src_w, sh = pl->src_h;
    agc_up_surface_t f[2][W], a[2][W];
    for (int s = 0; s < 2; ++s)
        for (int j = 0; j < W; ++j) {
            f[s][j] = up_surface(UP_SLOT_UL_F + s * W + j, sw, sh, 1);
            a[s][j] = up_surface(UP_SLOT_UL_A + s * W + j, sw, sh, 1);
        }

    agc_up_tex_t cur[W + 1], acc[W];
    int have_acc = 0, pass = 0, apass = 0, rc = 0;
    if (reuse) {
        /* The accumulators the last full run ended in. */
        const int aset = (EVO_AGC_UP_UL_LAYERS - 1 - EVO_AGC_UP_UL_FED_FIRST) & 1;
        for (int j = 0; j < W; ++j)
            acc[j] = up_tex(&a[aset][j], 0);
    }
    for (int layer = 0; !reuse && layer < EVO_AGC_UP_UL_LAYERS && rc == 0; ++layer) {
        const int set = layer & 1;
        agc_up_tex_t in[W];
        for (int j = 0; j < W; ++j)
            in[j] = layer ? cur[j] : *l0_tex;
        for (int j = 0; j < W && rc == 0; ++j, ++pass)
            rc = agc_up_pass(EVO_AGC_PIPE_UP_UL_CONV0 + pass, &f[set][j], 0, 0,
                             (int)sw, (int)sh, full, in, layer ? W : 1);
        for (int j = 0; j < W; ++j)
            cur[j] = up_tex(&f[set][j], 0);
        if (layer < EVO_AGC_UP_UL_FED_FIRST)
            continue;
        const int aset = (layer - EVO_AGC_UP_UL_FED_FIRST) & 1;
        for (int j = 0; j < W && rc == 0; ++j, ++apass) {
            cur[W] = have_acc ? acc[j] : cur[0];
            rc = agc_up_pass(EVO_AGC_PIPE_UP_UL_ACC0 + apass, &a[aset][j], 0, 0,
                             (int)sw, (int)sh, full, cur, have_acc ? W + 1 : W);
        }
        for (int j = 0; j < W; ++j)
            acc[j] = up_tex(&a[aset][j], 0);
        have_acc = 1;
    }
    if (rc == 0) {
        const agc_up_tex_t fin[4] = { *l0_tex, acc[0], acc[1], acc[2] };
        rc = agc_up_pass(EVO_AGC_PIPE_UP_RGB_FINAL, scan, pl->x0, pl->y0,
                         pl->x1 - pl->x0, pl->y1 - pl->y0, pl->uv, fin, 4);
    }
    return rc;
}

/*
 * #123 FSRCNNX x2 8-0-4-1 ("Live action"). Every intermediate is source-size
 * RGBA16F (4 channels each). The network's surfaces map onto block 0:
 *
 *   slot 1 FEATURE1 (then SUBCONV1)  slot 3 MODEL21 (then RES1)  slot 5 MODEL1
 *   slot 2 FEATURE2                  slot 4 MODEL22 (then RES2)  slot 6 MODEL2
 *
 * FEATURE1/2 are written by passes 0-1 and read again by 10-11, so they must
 * not be reused before then. RES1/2 reuse MODEL21/22, which pass 9 read last;
 * SUBCONV1 reuses FEATURE1, which pass 10 read last. Pass order and bindings
 * follow the vendored FSRCNNX_x2_8-0-4-1.glsl hook by hook.
 *
 * /mnt/usb0/evo_fx_plain_barrier forces the old barrier, so the same frame
 * can be compared with and without the wait.
 *
 * reuse: a redraw of the frame the network last ran on (agc_upscale_run).
 * SUBCONV1 in slot 1 still holds its output, so only the final pass runs.
 */
static int agc_upscale_run_fx(const agc_up_plan_t *pl, const agc_up_tex_t *l0_tex,
                              const agc_up_surface_t *scan, int reuse)
{
    static const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const int s_plain = agc_fx_plain_barrier();
    const uint32_t sw = pl->src_w, sh = pl->src_h;
    agc_up_surface_t s[7];
    for (int i = 1; i < 7; ++i)
        s[i] = up_surface(i, sw, sh, 1);
    enum { F1 = 1, F2 = 2, M21 = 3, M22 = 4, M1 = 5, M2 = 6, RES1 = 3, RES2 = 4, SUB = 1 };
    /* {output slot, inputs (0 = L0)} per pass, in draw order. */
    static const struct { int out; int in[3]; int n; } k_pass[EVO_AGC_UP_FX_PASSES] = {
        { F1,   { 0 },            1 },  /* feature map 1     <- LUMA */
        { F2,   { 0 },            1 },  /* feature map 2     <- LUMA */
        { M21,  { F1, F2 },       2 },  /* mapping 1_1 */
        { M22,  { F1, F2 },       2 },  /* mapping 1_2 */
        { M1,   { M21, M22 },     2 },  /* mapping 2_1 */
        { M2,   { M21, M22 },     2 },  /* mapping 2_2 */
        { M21,  { M1, M2 },       2 },  /* mapping 3_1 */
        { M22,  { M1, M2 },       2 },  /* mapping 3_2 */
        { M1,   { M21, M22 },     2 },  /* mapping 4_1 */
        { M2,   { M21, M22 },     2 },  /* mapping 4_2 */
        { RES1, { M1, M2, F1 },   3 },  /* sub-band residuals 1 */
        { RES2, { M1, M2, F2 },   3 },  /* sub-band residuals 2 */
        { SUB,  { RES1, RES2 },   2 },  /* sub-pixel convolution */
    };
    g_agc_dev.up.strong_bar = !s_plain;
    int rc = 0;
    for (int p = 0; !reuse && p < EVO_AGC_UP_FX_PASSES && rc == 0; ++p) {
        agc_up_tex_t in[3];
        for (int j = 0; j < k_pass[p].n; ++j)
            in[j] = k_pass[p].in[j] ? up_tex(&s[k_pass[p].in[j]], 0) : *l0_tex;
        rc = agc_up_pass(EVO_AGC_PIPE_UP_FX_P0 + p, &s[k_pass[p].out], 0, 0,
                         (int)sw, (int)sh, full, in, k_pass[p].n);
    }
    g_agc_dev.up.strong_bar = 0;
    if (rc == 0) {
        const agc_up_tex_t fin[2] = { *l0_tex, up_tex(&s[SUB], 0) };
        rc = agc_up_pass(EVO_AGC_PIPE_UP_FX_FINAL, scan, pl->x0, pl->y0,
                         pl->x1 - pl->x0, pl->y1 - pl->y0, pl->uv, fin, 2);
    }
    return rc;
}

/* Read by the redraw cache below; defined with the deep-black and HDR code. */
static int g_deep_black_mode;
static int g_hdr_peak_nits;
static int g_hdr_map_mode;

/* Everything after the YUV pass has filled L0.
 *
 * pts_us is the source frame (INT64_MIN: unknown, never reuse). The same
 * frame is drawn more than once - into the other scanout buffer, and on every
 * refresh while a subtitle or the OSD is over it, because that clears the
 * buffer - and the network's output for it is still in the scratch slots. So
 * a redraw of the frame it last ran on, with the same plan and picture
 * settings, runs only the final pass. Measured on a PS5 Pro, 960x540 -> 4K,
 * AI Maximum: 56 network runs a second on a 6 fps file with PGS subtitles
 * shown a third of the time, where once per source frame is enough. */
static int agc_upscale_run(const agc_up_plan_t *pl, int pipe_id, int ten_bit,
                           int color_trc, int has_dovi, int64_t pts_us)
{
    static const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const uint32_t sw = pl->src_w, sh = pl->src_h;
    const int vw = pl->x1 - pl->x0, vh = pl->y1 - pl->y0;

    agc_up_surface_t l0 = up_surface(UP_SLOT_L0, sw, sh, pl->deep);
    agc_up_surface_t scan;
    memset(&scan, 0, sizeof(scan));
    scan.scanout = 1;
    agc_up_tex_t l0_tex = up_tex(&l0, 1);
    int rc = 0;

    evo_agc_up_net_key_t key;
    evo_agc_up_build_key(&key, pl->mode, pl->net, ten_bit, sw, sh,
                         pl->x0, pl->y0, pl->x1, pl->y1, pl->uv,
                         pipe_id, g_agc_dev.is_hdr, color_trc,
                         g_deep_black_mode, g_hdr_peak_nits, g_hdr_map_mode,
                         pl->restore, has_dovi);
    /* AI Standard (net 0) never reuses (#293); Dolby Vision param blocks
     * never reuse either. */
    const int reuse = evo_agc_up_can_reuse(g_agc_dev.up.net_valid,
                                           g_agc_dev.up.net_pts,
                                           &g_agc_dev.up.net_key,
                                           pts_us, &key);
    /* Invalid until this run's passes are recorded; set again below. */
    g_agc_dev.up.net_valid = 0;

    /* #293: order L0 and all dependent writes, including optional Restore.
     * Keep Standard redraws uncached until verified on hardware. */
    if (!reuse && pl->mode == EVO_AGC_UPSCALE_AI && pl->net < 2) {
        g_agc_dev.up.strong_bar = 1;
        agc_up_barrier();
    }

    /* AI RESTORE: Anime4K Restore M at the source size, L0 -> R, through
     * Upscale M's slots (free until the upscale network runs). The network
     * and its final pass then read R where they read L0. */
    if (pl->restore) {
        agc_up_surface_t r = up_surface(pl->net == 2 ? UP_SLOT_R_UL : UP_SLOT_R, sw, sh, 1);
        if (!reuse) {
            agc_up_surface_t rf[2] = { up_surface(UP_SLOT_F0, sw, sh, 1),
                                       up_surface(UP_SLOT_F0 + 1, sw, sh, 1) };
            agc_up_surface_t ra[2] = { up_surface(UP_SLOT_A0, sw, sh, 1),
                                       up_surface(UP_SLOT_A0 + 1, sw, sh, 1) };
            agc_up_tex_t in = up_tex(&l0, 0), acc = {0};
            for (int i = 0; i < EVO_AGC_UP_M_CONVS && rc == 0; ++i) {
                rc |= agc_up_pass(EVO_AGC_PIPE_UP_RST_CONV0 + i, &rf[i & 1], 0, 0,
                                  (int)sw, (int)sh, full, &in, 1);
                in = up_tex(&rf[i & 1], 0);
                const agc_up_tex_t acc_in[2] = { in, acc };
                rc |= agc_up_pass(EVO_AGC_PIPE_UP_RST_ACC0 + i, &ra[i & 1], 0, 0,
                                  (int)sw, (int)sh, full, acc_in, i ? 2 : 1);
                acc = up_tex(&ra[i & 1], 0);
            }
            const agc_up_tex_t fin[2] = { up_tex(&l0, 0), acc };
            if (rc == 0)
                rc |= agc_up_pass(EVO_AGC_PIPE_UP_RST_FINAL, &r, 0, 0, (int)sw, (int)sh,
                                  full, fin, 2);
        }
        l0_tex = up_tex(&r, 1);
        if (rc)
            goto done;
    }

    if (pl->mode == EVO_AGC_UPSCALE_SHARP) {
        agc_up_surface_t e = up_surface(UP_SLOT_E, (uint32_t)vw, (uint32_t)vh, pl->deep);
        const agc_up_tex_t e_tex = up_tex(&e, 0);
        if (!reuse)
            rc = agc_up_pass(EVO_AGC_PIPE_UP_EASU, &e, 0, 0, vw, vh, pl->uv, &l0_tex, 1);
        if (rc == 0)
            rc = agc_up_pass(EVO_AGC_PIPE_UP_RCAS, &scan, pl->x0, pl->y0, vw, vh, full, &e_tex, 1);
    } else {
        agc_up_surface_t f[2] = { up_surface(UP_SLOT_F0, sw, sh, 1),
                                  up_surface(UP_SLOT_F0 + 1, sw, sh, 1) };
        agc_up_surface_t a[2] = { up_surface(UP_SLOT_A0, sw, sh, 1),
                                  up_surface(UP_SLOT_A0 + 1, sw, sh, 1) };
        agc_up_tex_t in = l0_tex, residual;
        if (pl->net == 2) {
            rc = agc_upscale_run_ul(pl, &l0_tex, &scan, reuse);
            goto done;
        }
        if (pl->net == 3) {
            rc = agc_upscale_run_fx(pl, &l0_tex, &scan, reuse);
            goto done;
        }
        if (reuse) {
            /* Where the last full run left its residual. */
            residual = !pl->net ? up_tex(&f[(EVO_AGC_UP_S_CONVS - 1) & 1], 0)
                                : up_tex(&a[(EVO_AGC_UP_M_CONVS - 1) & 1], 0);
        } else if (!pl->net) {
            for (int i = 0; i < EVO_AGC_UP_S_CONVS && rc == 0; ++i) {
                rc |= agc_up_pass(EVO_AGC_PIPE_UP_S_CONV0 + i, &f[i & 1], 0, 0,
                                  (int)sw, (int)sh, full, &in, 1);
                in = up_tex(&f[i & 1], 0);
            }
            residual = in;
        } else {
            agc_up_tex_t acc = {0};
            for (int i = 0; i < EVO_AGC_UP_M_CONVS && rc == 0; ++i) {
                rc |= agc_up_pass(EVO_AGC_PIPE_UP_M_CONV0 + i, &f[i & 1], 0, 0,
                                  (int)sw, (int)sh, full, &in, 1);
                in = up_tex(&f[i & 1], 0);
                const agc_up_tex_t acc_in[2] = { in, acc };
                rc |= agc_up_pass(EVO_AGC_PIPE_UP_M_ACC0 + i, &a[i & 1], 0, 0,
                                  (int)sw, (int)sh, full, acc_in, i ? 2 : 1);
                acc = up_tex(&a[i & 1], 0);
            }
            residual = acc;
        }
        const agc_up_tex_t fin[2] = { l0_tex, residual };
        if (rc == 0)
            rc |= agc_up_pass(EVO_AGC_PIPE_UP_A4K_FINAL, &scan, pl->x0, pl->y0, vw, vh,
                              pl->uv, fin, 2);
    }

done:
    g_agc_dev.up.strong_bar = 0;
    agc_up_restore_scanout();
    if (rc == 0) {
        g_agc_dev.up.this_frame = 1;
        if (pts_us != INT64_MIN && evo_agc_up_key_reusable(&key)) {
            g_agc_dev.up.net_valid = 1;
            g_agc_dev.up.net_pts = pts_us;
            memcpy(&g_agc_dev.up.net_key, &key, sizeof(key));
        }
        if (reuse)
            g_agc_dev.up.reused++;
    } else {
        static int s_fail_log = 4;
        if (s_fail_log > 0) {
            s_fail_log--;
            evo_boot_log("agc upscale: chain FAILED mode=%s src=%ux%u (ring_fail=%u tex_fail=%u)",
                         k_up_mode_name[pl->mode], sw, sh,
                         g_agc_dev.ring_alloc_fail, g_agc_dev.tex_alloc_fail);
        }
    }
    return rc ? -1 : 0;
}

/* frame_end hands over the GPU time of every upscaled frame. Two windows in a
 * row over budget (~4 s at 60 fps, so one slow frame cannot trip it) cap the
 * mode one step: AI -> Sharp -> Off, for the rest of the session. */
static void agc_upscale_note_gpu_time(uint64_t us)
{
    g_agc_dev.up.window_us += us;
    if (++g_agc_dev.up.window_frames < EVO_AGC_UP_WINDOW)
        return;
    const uint64_t avg = g_agc_dev.up.window_us / g_agc_dev.up.window_frames;
    evo_boot_log("agc upscale us=%llu n=%u reused=%u mode=%s budget_us=%u (frame GPU submit->retire, 100 us grain)",
                 (unsigned long long)avg, g_agc_dev.up.window_frames, g_agc_dev.up.reused,
                 g_agc_dev.up.label, EVO_AGC_UP_BUDGET_US);
    g_agc_dev.up.window_us = 0;
    g_agc_dev.up.window_frames = 0;
    g_agc_dev.up.reused = 0;

    if (avg <= EVO_AGC_UP_BUDGET_US) {
        g_agc_dev.up.over_budget_windows = 0;
        return;
    }
    if (++g_agc_dev.up.over_budget_windows < 2)
        return;
    g_agc_dev.up.over_budget_windows = 0;
    /* AI RESTORE goes first: the picture keeps its network size. */
    if (g_agc_dev.up.last_key[1] == EVO_AGC_UPSCALE_AI && g_agc_dev.up.restore_on) {
        g_agc_dev.up.restore_cap = 0;
        g_agc_dev.up.downgrade_notice = EVO_AGC_UPSCALE_AI;
        evo_boot_log("agc upscale: over budget (us=%llu > %u) - AI RESTORE off "
                     "for this session", (unsigned long long)avg, EVO_AGC_UP_BUDGET_US);
        return;
    }
    /* A big network steps down one size before AI gives way to Sharp. */
    /* FSRCNNX (net 3) has no smaller size: it goes straight to Sharp below. */
    if (g_agc_dev.up.last_key[1] == EVO_AGC_UPSCALE_AI && g_agc_dev.up.last_key[2] > 0 &&
        g_agc_dev.up.last_key[2] < 3) {
        static const char *const k_net[] = { "Standard", "Large", "Maximum" };
        const int from_net = g_agc_dev.up.last_key[2];
        g_agc_dev.up.net_cap = from_net - 1;
        g_agc_dev.up.downgrade_notice = EVO_AGC_UPSCALE_AI;
        evo_boot_log("agc upscale: over budget (us=%llu > %u) - AI %s -> AI %s "
                     "for this session", (unsigned long long)avg, EVO_AGC_UP_BUDGET_US,
                     k_net[from_net], k_net[from_net - 1]);
        return;
    }
    const int from = g_agc_dev.up.last_key[1];
    const int to = from > EVO_AGC_UPSCALE_OFF ? from - 1 : EVO_AGC_UPSCALE_OFF;
    g_agc_dev.up.cap = to;
    g_agc_dev.up.downgrade_notice = to;
    evo_boot_log("agc upscale: over budget (us=%llu > %u) - %s -> %s for this session",
                 (unsigned long long)avg, EVO_AGC_UP_BUDGET_US,
                 k_up_mode_name[from], k_up_mode_name[to]);
}

/* #119 Deep Blacks. A plain store read by the next video draw - no reload, no
 * extra pass: the three numbers ride in the VideoConstants slice the quad
 * already allocates. {floor, knee, toe slope}; see DEEP_BLACK in
 * tools/gen_video_pipes.py for the curve. */
static int g_deep_black_mode = EVO_AGC_DEEP_BLACK_OFF;
static const float k_deep_black[3][3] = {
    { 0.000f, 0.000f, 0.00f },   /* off: knee 0 = shader bypass */
    { 0.012f, 0.060f, 0.55f },   /* low */
    { 0.025f, 0.120f, 0.30f },   /* high */
};

void evo_agc_deepblack_set_mode(int mode)
{
    if (mode < EVO_AGC_DEEP_BLACK_OFF || mode > EVO_AGC_DEEP_BLACK_HIGH)
        mode = EVO_AGC_DEEP_BLACK_OFF;
    g_deep_black_mode = mode;
}

const char *evo_agc_deepblack_badge(void)
{
    switch (g_deep_black_mode) {
    case EVO_AGC_DEEP_BLACK_LOW:  return "DEEP BLACKS · LOW";
    case EVO_AGC_DEEP_BLACK_HIGH: return "DEEP BLACKS · HIGH";
    default:                      return "";
    }
}

void evo_agc_upscale_set_mode(int mode)
{
    if (mode < EVO_AGC_UPSCALE_OFF || mode > EVO_AGC_UPSCALE_AI)
        mode = EVO_AGC_UPSCALE_OFF;
    if (mode == g_agc_dev.up.requested)
        return;
    /* A fresh choice in Settings is a fresh chance: drop the GPU-time cap. */
    g_agc_dev.up.requested = mode;
    g_agc_dev.up.cap = EVO_AGC_UPSCALE_AI;
    g_agc_dev.up.net_cap = 2;
    g_agc_dev.up.restore_cap = 1;
    g_agc_dev.up.over_budget_windows = 0;
    g_agc_dev.up.window_frames = 0;
    g_agc_dev.up.window_us = 0;
}

void evo_agc_upscale_set_network(int pref)
{
    if (pref < EVO_AGC_UPNET_AUTO || pref > EVO_AGC_UPNET_LIVE)
        pref = EVO_AGC_UPNET_AUTO;
    if (pref == g_agc_dev.up.net_pref)
        return;
    g_agc_dev.up.net_pref = pref;
    g_agc_dev.up.net_cap = 2;
    g_agc_dev.up.restore_cap = 1;
    g_agc_dev.up.over_budget_windows = 0;
    g_agc_dev.up.window_frames = 0;
    g_agc_dev.up.window_us = 0;
}

void evo_agc_upscale_set_restore(int on)
{
    on = on ? 1 : 0;
    if (on == g_agc_dev.up.restore_req)
        return;
    g_agc_dev.up.restore_req = on;
    g_agc_dev.up.restore_cap = 1;
    g_agc_dev.up.over_budget_windows = 0;
    g_agc_dev.up.window_frames = 0;
    g_agc_dev.up.window_us = 0;
}

const char *evo_agc_upscale_label(void)
{
    return g_agc_dev.up.label ? g_agc_dev.up.label : "Off";
}

int evo_agc_upscale_take_downgrade(void)
{
    const int v = g_agc_dev.up.downgrade_notice;
    g_agc_dev.up.downgrade_notice = -1;
    return v;
}

/* =========================================================================
 * #105 Frame Interpolation (Motion Smoothing)
 * ========================================================================= */

typedef struct {
    int      mode;                        /* EVO_AGC_MOTION_SMOOTH_LOW or HIGH */
    float    phase;
    uint32_t src_w, src_h;
    int      x0, y0, x1, y1;
    float    uv[4];
    int      lsfg;                        /* #376: the LSFG 3.1 backend runs this pair */
} agc_interp_plan_t;

static int agc_lsfg_wanted(uint32_t src_w, uint32_t src_h);

static void agc_interp_note_gpu_time(uint64_t us)
{
    g_agc_dev.interp.window_us += us;
    if (++g_agc_dev.interp.window_frames < EVO_AGC_UP_WINDOW)
        return;
    const uint64_t avg = g_agc_dev.interp.window_us / g_agc_dev.interp.window_frames;
    evo_boot_log("agc interp us=%llu n=%u mode=%s budget_us=%u",
                 (unsigned long long)avg, g_agc_dev.interp.window_frames,
                 g_agc_dev.interp.label, EVO_AGC_UP_BUDGET_US);
    g_agc_dev.interp.window_us = 0;
    g_agc_dev.interp.window_frames = 0;

    if (avg <= EVO_AGC_UP_BUDGET_US) {
        g_agc_dev.interp.over_budget_windows = 0;
        return;
    }
    if (++g_agc_dev.interp.over_budget_windows < 2)
        return;
    g_agc_dev.interp.over_budget_windows = 0;
    /* #376: the trigger file means "measure LSFG": this submit-to-retire time
     * includes the wait for the scanout buffer, so it does not decide here. */
    if (g_lsfg.forced && g_agc_dev.interp.label && !strcmp(g_agc_dev.interp.label, "LSFG")) {
        evo_boot_log("agc interp: over budget (us=%llu) but LSFG is forced - kept",
                     (unsigned long long)avg);
        return;
    }

    const int from = g_agc_dev.interp.cap;
    const int to = (from > EVO_AGC_MOTION_SMOOTH_OFF) ? from - 1 : EVO_AGC_MOTION_SMOOTH_OFF;
    g_agc_dev.interp.cap = to;
    g_agc_dev.interp.downgrade_notice = to;
    evo_boot_log("agc interp: over budget (us=%llu > %u) - %s -> %s for this session",
                 (unsigned long long)avg, EVO_AGC_UP_BUDGET_US,
                 (from == EVO_AGC_MOTION_SMOOTH_HIGH) ? "High" : (from == EVO_AGC_MOTION_SMOOTH_LOW) ? "Low" : "Off",
                 (to == EVO_AGC_MOTION_SMOOTH_HIGH) ? "High" : (to == EVO_AGC_MOTION_SMOOTH_LOW) ? "Low" : "Off");
}

void evo_agc_motion_smoothing_set_mode(int mode)
{
    if (mode < EVO_AGC_MOTION_SMOOTH_OFF || mode > EVO_AGC_MOTION_SMOOTH_HIGH)
        mode = EVO_AGC_MOTION_SMOOTH_OFF;
    if (mode == g_agc_dev.interp.requested)
        return;
    /* The resident pair and its vector field belong to the old mode (Low and
     * High search to different precision), so drop them rather than warp one
     * more frame with vectors nobody asked for. */
    evo_agc_motion_smoothing_reset();
    g_agc_dev.interp.requested = mode;
    g_agc_dev.interp.cap = EVO_AGC_MOTION_SMOOTH_HIGH;
    g_agc_dev.interp.over_budget_windows = 0;
    g_agc_dev.interp.window_frames = 0;
    g_agc_dev.interp.window_us = 0;
}

void evo_agc_motion_smoothing_set_phase(float phase)
{
    if (phase < 0.0f) phase = 0.0f;
    if (phase > 1.0f) phase = 1.0f;
    g_agc_dev.interp.phase = phase;
}

void evo_agc_motion_smoothing_set_source_fps(double fps)
{
    g_agc_dev.interp.source_fps = fps;
}

const char *evo_agc_motion_smoothing_label(void)
{
    return g_agc_dev.interp.label ? g_agc_dev.interp.label : "Off";
}

int evo_agc_motion_smoothing_take_downgrade(void)
{
    const int v = g_agc_dev.interp.downgrade_notice;
    g_agc_dev.interp.downgrade_notice = -1;
    return v;
}

int evo_agc_motion_smoothing_is_active(void)
{
    return g_agc_dev.interp.active_plan;
}

void evo_agc_motion_smoothing_reset(void)
{
    g_agc_dev.interp.have_a = 0;
    g_agc_dev.interp.have_b = 0;
    g_agc_dev.interp.me_done = 0;
    g_agc_dev.interp.pts_a = -1;
    g_agc_dev.interp.pts_b = -1;
    g_agc_dev.interp.resident_slot_a = UP_SLOT_INTERP_A;
    g_agc_dev.interp.resident_slot_b = UP_SLOT_INTERP_B;
    g_agc_dev.interp.active_plan = 0;
    /* -1 is "nothing to report". The zeroed struct left it at 0, which is
     * EVO_AGC_MOTION_SMOOTH_OFF, so the first take_downgrade() of a session
     * toasted "GPU over budget - turned off" before a single frame had been
     * measured. */
    g_agc_dev.interp.downgrade_notice = -1;
}

static int agc_motion_smoothing_plan(uint32_t src_w, uint32_t src_h, int ten_bit,
                                    float sx, float sy, agc_interp_plan_t *pl)
{
    int mode = g_agc_dev.interp.requested;
    /* #376: LSFG counts as High, so the GPU budget's first step down (High ->
     * Low) hands the pair back to the built-in passes. */
    const int lsfg_want = agc_lsfg_wanted(src_w, src_h);
    if (lsfg_want)
        mode = EVO_AGC_MOTION_SMOOTH_HIGH;
    if (mode > g_agc_dev.interp.cap)
        mode = g_agc_dev.interp.cap;
    const int lsfg = lsfg_want && mode == EVO_AGC_MOTION_SMOOTH_HIGH;
    const char *reason = NULL;

    const float W = (float)g_agc_dev.width, H = (float)g_agc_dev.height;
    const float img_w = sx * W, img_h = sy * H;

    /* Visible part of the image, in whole pixels, and the source UV it shows. */
    const float fx0 = (W - img_w) * 0.5f, fy0 = (H - img_h) * 0.5f;
    int x0 = (int)(fx0 + 0.5f), y0 = (int)(fy0 + 0.5f);
    int x1 = (int)(fx0 + img_w + 0.5f), y1 = (int)(fy0 + img_h + 0.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_agc_dev.width) x1 = g_agc_dev.width;
    if (y1 > g_agc_dev.height) y1 = g_agc_dev.height;

    if (mode != EVO_AGC_MOTION_SMOOTH_OFF) {
        if (ten_bit)
            reason = "10-bit/HDR";
        else if (g_agc_dev.interp.source_fps >= 49.0)
            reason = ">= 50 fps";
        else if (!lsfg && (src_w > 1920 || src_h > 1080))
            reason = "source > 1080p";
        else if (x1 <= x0 || y1 <= y0 || !up_fits(src_w, src_h, 4u))
            reason = "size";
        else if (!g_agc_dev.pipelines[EVO_AGC_PIPE_INTERP_WARP].valid ||
                 (!lsfg && !(g_agc_dev.pipelines[EVO_AGC_PIPE_INTERP_PYR].valid &&
                             g_agc_dev.pipelines[EVO_AGC_PIPE_INTERP_ME].valid &&
                             g_agc_dev.pipelines[EVO_AGC_PIPE_INTERP_MEDIAN].valid)))
            reason = "unavailable";
        else if (agc_upscale_alloc(1) != 0)
            reason = "scratch alloc failed";
    }

    if (reason || mode == EVO_AGC_MOTION_SMOOTH_OFF) {
        g_agc_dev.interp.label = (mode == EVO_AGC_MOTION_SMOOTH_OFF) ? "Off"
            : !strcmp(reason, ">= 50 fps") ? "Off (>= 50 fps)"
            : !strcmp(reason, "10-bit/HDR") ? "Off (10-bit/HDR)"
            : !strcmp(reason, "source > 1080p") ? "Off (source > 1080p)"
            : !strcmp(reason, "scratch alloc failed") ? "Off (scratch alloc failed)"
            : "Off (unavailable)";
        if (g_agc_dev.interp.cap == EVO_AGC_MOTION_SMOOTH_OFF &&
            g_agc_dev.interp.requested != EVO_AGC_MOTION_SMOOTH_OFF)
            g_agc_dev.interp.label = "Off (GPU over budget)";
        mode = EVO_AGC_MOTION_SMOOTH_OFF;
    } else {
        g_agc_dev.interp.label = lsfg ? "LSFG" :
                                 (mode == EVO_AGC_MOTION_SMOOTH_HIGH) ? "High" : "Low";
    }

    /* The phase is deliberately NOT in the key: it changes every vsync, so
     * keying on it logged a line per presented frame. */
    const int key[5] = { g_agc_dev.interp.requested, mode, (int)src_w, (int)src_h,
                         (int)(g_agc_dev.interp.source_fps * 100) };
    if (memcmp(key, g_agc_dev.interp.last_key, sizeof(key)) != 0) {
        memcpy(g_agc_dev.interp.last_key, key, sizeof(key));
        if (g_agc_dev.interp.requested != EVO_AGC_MOTION_SMOOTH_OFF || lsfg_want) {
            if (reason)
                evo_boot_log("agc interp: bypass requested=%d reason=%s src=%ux%u fps=%.2f",
                             g_agc_dev.interp.requested, reason, src_w, src_h,
                             g_agc_dev.interp.source_fps);
            else
                evo_boot_log("agc interp: mode=%s src=%ux%u -> rect=%d,%d %dx%d fps=%.2f phase=%.2f",
                             g_agc_dev.interp.label, src_w, src_h, x0, y0, x1 - x0, y1 - y0,
                             g_agc_dev.interp.source_fps, g_agc_dev.interp.phase);
        }
    }

    /* Every time it turns itself on or off, with everything that decides it.
     * The keyed log above cannot report a bypass while `requested` is Off, and
     * says nothing at all when the plan simply stops being reached - which is
     * exactly the state worth knowing about. */
    const int now_active = (mode != EVO_AGC_MOTION_SMOOTH_OFF);
    if (now_active != g_agc_dev.interp.active_plan)
        evo_boot_log("agc interp: %s requested=%d cap=%d mode=%d reason=%s "
                     "src=%ux%u ten=%d fps=%.2f rect=%d,%d %dx%d",
                     now_active ? "ON" : "OFF", g_agc_dev.interp.requested,
                     g_agc_dev.interp.cap, mode, reason ? reason : "-",
                     src_w, src_h, ten_bit, g_agc_dev.interp.source_fps,
                     x0, y0, x1 - x0, y1 - y0);
    g_agc_dev.interp.active_plan = now_active;
    if (mode == EVO_AGC_MOTION_SMOOTH_OFF)
        return 0;

    /* Self-heal rather than hand the GPU an address built from a slot number
     * nobody set: every one of these surfaces is a render target, so a wrong
     * base is a GPU page fault, not a wrong picture. */
    if ((g_agc_dev.interp.resident_slot_a != UP_SLOT_INTERP_A &&
         g_agc_dev.interp.resident_slot_a != UP_SLOT_INTERP_B) ||
        (g_agc_dev.interp.resident_slot_b != UP_SLOT_INTERP_A &&
         g_agc_dev.interp.resident_slot_b != UP_SLOT_INTERP_B) ||
        g_agc_dev.interp.resident_slot_a == g_agc_dev.interp.resident_slot_b) {
        evo_boot_log("agc interp: resident slots were %d/%d - resetting",
                     g_agc_dev.interp.resident_slot_a, g_agc_dev.interp.resident_slot_b);
        evo_agc_motion_smoothing_reset();
        g_agc_dev.interp.active_plan = 1;
    }

    pl->mode = mode;
    pl->lsfg = lsfg;
    pl->phase = g_agc_dev.interp.phase;
    pl->src_w = src_w;
    pl->src_h = src_h;
    pl->x0 = x0; pl->y0 = y0; pl->x1 = x1; pl->y1 = y1;
    pl->uv[0] = ((float)x0 - fx0) / img_w;
    pl->uv[1] = ((float)y0 - fy0) / img_h;
    pl->uv[2] = (float)(x1 - x0) / img_w;
    pl->uv[3] = (float)(y1 - y0) / img_h;
    return 1;
}

/* Write a digit to /mnt/usb0/evo_interp_stage to stop the chain early:
 *   1 = pyramid only   2 = + motion estimation   3 = + median
 * Anything below 4 also forces the warp to pass frame A straight through, so
 * the stage under test is the last thing the GPU is asked to do. A GPU page
 * fault kills the process with no log of its own, so bisecting it needs to be
 * possible without a rebuild. 0 or absent = the whole chain. */
static int agc_interp_stage(void)
{
    static int s_stage = -1;
    if (s_stage < 0) {
        s_stage = 4;
        FILE *f = fopen("/mnt/usb0/evo_interp_stage", "r");
        if (f) {
            int v = 0;
            if (fscanf(f, "%d", &v) == 1 && v > 0 && v < 4)
                s_stage = v;
            fclose(f);
        }
        if (s_stage != 4)
            evo_boot_log("agc interp: stage limit %d", s_stage);
    }
    return s_stage;
}

/* Motion estimation for the pair now resident, once per source frame: the
 * 24 presented vsyncs a second each re-run only the warp. That is why this
 * can afford a real search. */
static int agc_interp_run_me(uint32_t src_w, uint32_t src_h, int mode)
{
    const int stage = agc_interp_stage();
    static const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const uint32_t mv_w = (src_w + 15u) / 16u;
    const uint32_t mv_h = (src_h + 15u) / 16u;
    const uint32_t pyr_w = (src_w + 3u) / 4u;
    const uint32_t pyr_h = (src_h + 3u) / 4u;
    g_agc_dev.interp.mv_w = mv_w;
    g_agc_dev.interp.mv_h = mv_h;

    agc_up_surface_t surf_a = up_surface(g_agc_dev.interp.resident_slot_a, src_w, src_h, 0);
    agc_up_surface_t surf_b = up_surface(g_agc_dev.interp.resident_slot_b, src_w, src_h, 0);
    agc_up_surface_t surf_pyr = up_surface(UP_SLOT_INTERP_PYR, pyr_w, pyr_h, 1);
    agc_up_surface_t surf_mv0 = up_surface(UP_SLOT_INTERP_MV0, mv_w, mv_h, 1);
    agc_up_surface_t surf_mv1 = up_surface(UP_SLOT_INTERP_MV1, mv_w, mv_h, 1);

    /* Bilinear, not point: the search samples between pixels, and every tap is
     * a 2x2 box average only because the sampler filters it. */
    const agc_up_tex_t tex_frames[2] = { up_tex(&surf_a, 1), up_tex(&surf_b, 1) };

    /* Every address the GPU is about to touch, once per session. A wrong one
     * here is a page fault, which the console reports as a crash with no EVO
     * log line at all - so print them before the first submit, not after. */
    static int s_logged_surfaces;
    if (!s_logged_surfaces) {
        s_logged_surfaces = 1;
        evo_boot_log("agc interp surfaces: blk1=%p A=s%d@%llx B=s%d@%llx "
                     "pyr=%ux%u@%llx mv=%ux%u @%llx/%llx fits(pyr=%d mv=%d frame=%d)",
                     (void *)g_agc_dev.up.mem_base[1],
                     g_agc_dev.interp.resident_slot_a, (unsigned long long)surf_a.addr,
                     g_agc_dev.interp.resident_slot_b, (unsigned long long)surf_b.addr,
                     pyr_w, pyr_h, (unsigned long long)surf_pyr.addr,
                     mv_w, mv_h, (unsigned long long)surf_mv0.addr,
                     (unsigned long long)surf_mv1.addr,
                     up_fits(pyr_w, pyr_h, 8u), up_fits(mv_w, mv_h, 8u),
                     up_fits(src_w, src_h, 4u));
        /* On the stick before the submit: a GPU page fault kills the process
         * outright and the queued tail never reaches the file. */
        evo_boot_log_flush();
    }

    /* Pass 1: quarter-res prefiltered luma for both frames in one target. */
    int rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_PYR, &surf_pyr, 0, 0,
                                (int)pyr_w, (int)pyr_h, full, NULL, tex_frames, 2);
    if (rc != 0 || stage < 2)
        return rc;

    /* Pass 2: coarse-to-fine block matching -> (mv.xy, residual, confidence). */
    const float params[4] = { 0.0f, (float)mode, 0.0f, 0.0f };
    const agc_up_tex_t tex_me[3] = {
        up_tex(&surf_a, 1), up_tex(&surf_b, 1), up_tex(&surf_pyr, 1)
    };
    rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_ME, &surf_mv0, 0, 0,
                            (int)mv_w, (int)mv_h, full, params, tex_me, 3);
    if (rc != 0 || stage < 3)
        return rc;

    /* Pass 3: vector median + 5x5 mean residual. */
    const agc_up_tex_t tex_mv0 = up_tex(&surf_mv0, 0);
    rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_MEDIAN, &surf_mv1, 0, 0,
                            (int)mv_w, (int)mv_h, full, NULL, &tex_mv0, 1);
    return rc;
}

/* Write a digit to /mnt/usb0/evo_interp_debug to replace the interpolated
 * picture with what the vector field holds: 1 = vectors (R/G) and area
 * residual (B), 2 = confidence, 3 = the final warp weight. Read once. */
static float agc_interp_debug_mode(void)
{
    static int s_mode = -1;
    if (s_mode < 0) {
        s_mode = 0;
        FILE *f = fopen("/mnt/usb0/evo_interp_debug", "r");
        if (f) {
            int v = 0;
            if (fscanf(f, "%d", &v) == 1 && v > 0 && v <= 3)
                s_mode = v;
            fclose(f);
        }
        if (s_mode)
            evo_boot_log("agc interp: debug view %d", s_mode);
    }
    return (float)s_mode;
}

static int agc_interp_run_warp(const agc_interp_plan_t *ipl, const agc_up_plan_t *upl)
{
    static const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const uint32_t sw = ipl->src_w, sh = ipl->src_h;
    const uint32_t mv_w = g_agc_dev.interp.mv_w ? g_agc_dev.interp.mv_w : (sw + 15u) / 16u;
    const uint32_t mv_h = g_agc_dev.interp.mv_h ? g_agc_dev.interp.mv_h : (sh + 15u) / 16u;

    agc_up_surface_t surf_a = up_surface(g_agc_dev.interp.resident_slot_a, sw, sh, 0);
    agc_up_surface_t surf_b = up_surface(g_agc_dev.interp.resident_slot_b, sw, sh, 0);
    agc_up_surface_t surf_mv = up_surface(UP_SLOT_INTERP_MV1, mv_w, mv_h, 1);

    /* The vector field is read with texelFetch and upsampled in the shader, so
     * it is bound unfiltered - bilinear across a motion boundary is a halo. */
    const agc_up_tex_t tex_warp[3] = {
        up_tex(&surf_a, 1),
        up_tex(&surf_b, 1),
        up_tex(&surf_mv, 0)
    };

    const int stage = agc_interp_stage();
    /* mode + 10 * debug view, in one channel - see the warp shader. */
    float params[4] = { ipl->phase,
                        (stage >= 4 ? (float)ipl->mode : 0.0f)
                            + 10.0f * agc_interp_debug_mode(),
                        0.0f, 0.0f };
    int rc = 0;

    if (upl) {
        agc_up_surface_t l0 = up_surface(UP_SLOT_L0, sw, sh, 0);
        g_agc_dev.up.net_valid = 0;
        rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_WARP, &l0, 0, 0,
                                (int)sw, (int)sh, full, params, tex_warp, 3);
        if (rc == 0) {
            evo_agc_flush_color_target();
            rc = agc_upscale_run(upl, EVO_AGC_PIPE_INTERP_WARP, 0, 0, 0, INT64_MIN);
        }
    } else {
        agc_up_surface_t scan;
        memset(&scan, 0, sizeof(scan));
        scan.scanout = 1;
        rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_WARP, &scan,
                                ipl->x0, ipl->y0, ipl->x1 - ipl->x0, ipl->y1 - ipl->y0,
                                ipl->uv, params, tex_warp, 3);
        agc_up_restore_scanout();
    }
    return rc;
}

static int agc_interp_present_surface(const agc_up_surface_t *surf_in,
                                      const agc_interp_plan_t *ipl, const agc_up_plan_t *upl);

static int agc_interp_present_single(int slot, const agc_interp_plan_t *ipl, const agc_up_plan_t *upl)
{
    agc_up_surface_t surf = up_surface(slot, ipl->src_w, ipl->src_h, 0);
    return agc_interp_present_surface(&surf, ipl, upl);
}

/* ---- #376 LSFG 3.1 backend: run ----------------------------------------- */

/* Wanted for this source? (the plan still applies every other rule) */
static int agc_lsfg_wanted(uint32_t src_w, uint32_t src_h)
{
    /* Re-read about every 2 s (one call per presented frame), so an A/B
     * recording can switch LSFG by adding / deleting the file over FTP. */
    static int s_read, s_calls;
    if (!s_read || ++s_calls >= 120) {
        s_calls = 0;
        FILE *flag = fopen("/mnt/usb0/evo_lsfg", "r");
        const int forced = flag != NULL;
        if (flag)
            fclose(flag);
        if (!s_read || forced != g_lsfg.forced)
            evo_boot_log("lsfg: state pack_rc=%d placed=%d forced=%d failed=%d label_ok=%d "
                         "dll=%s passes=%u", g_lsfg_load_rc, g_lsfg.placed, forced,
                         g_lsfg.failed, g_cs_label_ok, g_lsfg.pack.dll_version,
                         g_lsfg.pack.n_passes);
        g_lsfg.forced = forced;
        s_read = 1;
    }
    return g_lsfg.placed && g_lsfg.forced && !g_lsfg.failed && g_cs_label_ok >= 0 &&
           src_w >= 256u && src_h >= 256u && src_w <= 3840u && src_h <= 2160u;
}

/* LSFG's clock: presents x refresh period. While smoothing runs EVO presents
 * once per vsync (agc health: flip_waits == presents), so this is a vsync
 * clock. The CPU clock at the blit call wandered by up to a vsync (the render
 * loop is not vsync-aligned), which is +-0.4 of phase - a whole step. */
static int64_t agc_lsfg_vsync_us(void)
{
    const double hz = g_agc_dev.is_120hz ? 119.88 : 59.94;
    return (int64_t)((double)g_agc_dev.flip_arg * 1e6 / hz);
}

static void agc_lsfg_fail(const char *why)
{
    g_lsfg.failed = 1;
    evo_boot_log("lsfg: OFF for this session - %s", why);
}

static int agc_lsfg_prepare(uint32_t sw, uint32_t sh)
{
    if (!g_lsfg.logged) {
        g_lsfg.logged = 1;
        evo_boot_log("lsfg: pack dll=%s passes=%u isa=%u B precision=%s placed=%d",
                     g_lsfg.pack.dll_version, g_lsfg.pack.n_passes, g_lsfg.pack.isa_total,
                     g_lsfg.pack.precision ? "fp16" : "fp32", g_lsfg.placed);
    }
    if (g_lsfg.graph_ok && g_lsfg.graph.src_w == sw && g_lsfg.graph.src_h == sh)
        return 0;
    g_lsfg.graph_ok = 0;
    const float fs = sh > 1080u ? 1080.0f / (float)sh : 1.0f;
    int rc = evo_lsfg_graph_build(&g_lsfg.graph, &g_lsfg.pack, sw, sh, fs);
    if (rc != 0) {
        evo_boot_log("lsfg: graph build rc=%d for %ux%u", rc, sw, sh);
        agc_lsfg_fail("graph");
        return -1;
    }
    g_lsfg.out_offset = g_lsfg.graph.block_bytes;
    const uint64_t out_bytes = (uint64_t)((sw + 127u) / 128u) * ((sh + 127u) / 128u) * 0x10000u;
    const uint64_t total = g_lsfg.out_offset + out_bytes;
    if (!g_lsfg.mem) {
        g_lsfg.mem = agc_alloc_block(EVO_LSFG_BLOCK_BYTES, NULL);
        g_lsfg.mem_bytes = g_lsfg.mem ? EVO_LSFG_BLOCK_BYTES : 0u;
    }
    if (!g_lsfg.mem || total > g_lsfg.mem_bytes) {
        evo_boot_log("lsfg: needs %llu MB of images, block is %zu MB",
                     (unsigned long long)(total >> 20), g_lsfg.mem_bytes >> 20);
        agc_lsfg_fail("image memory");
        return -1;
    }
    /* Recycled direct memory is not zero; LSFG's history images are read
     * before they are first written. Streamed stores, nothing left in cache. */
    evo_agc_runtime_stream_fill(g_lsfg.mem, 0u, (size_t)total);
    g_lsfg.graph_ok = 1;
    g_lsfg.frame = 0;
    g_lsfg.have_analysis = 0;
    g_lsfg.cadence = 0.0;
    g_lsfg.pair_idx = 0;
    g_lsfg.clk_ok = 0;
    evo_boot_log("lsfg: graph %ux%u flow=%ux%u (scale %.3f) images=%d memory=%llu MB at %p",
                 sw, sh, g_lsfg.graph.flow_w, g_lsfg.graph.flow_h, (double)fs,
                 g_lsfg.graph.n_img, (unsigned long long)(total >> 20), (void *)g_lsfg.mem);
    evo_boot_log_flush();
    return 0;
}

static int agc_lsfg_tsharp(uint32_t *out, int ref)
{
    const evo_lsfg_graph_t *g = &g_lsfg.graph;
    const uint64_t base = (uint64_t)(uintptr_t)g_lsfg.mem;
    switch (ref) {
    case EVO_LSFG_REF_NULL:
        memset(out, 0, 8 * 4);
        return 0;
    case EVO_LSFG_REF_PREV:
    case EVO_LSFG_REF_CURR: {
        const int slot = ref == EVO_LSFG_REF_PREV ? g_agc_dev.interp.resident_slot_a
                                                  : g_agc_dev.interp.resident_slot_b;
        agc_up_surface_t s = up_surface(slot, g->src_w, g->src_h, 0);
        return evo_agc_build_tsharp_render_target(out, s.addr, g->src_w, g->src_h, 0);
    }
    case EVO_LSFG_REF_OUT:
        return evo_agc_build_tsharp_render_target(out, base + g_lsfg.out_offset,
                                                  g->src_w, g->src_h, 0);
    default:
        break;
    }
    if (ref < 0 || ref >= g->n_img)
        return -1;
    const evo_lsfg_image_t *im = &g->img[ref];
    return evo_agc_build_tsharp_linear(out, base + im->offset, im->w, im->h, im->pitch, im->fmt);
}

/* Descriptors + dispatch + barrier for each entry of a list. */
static int agc_lsfg_emit(const evo_lsfg_disp_t *list, int n, float phase)
{
    evo_agc_transient_ring_t *ring = &g_agc_dev.transient_ring;
    const uint32_t slot = g_agc_dev.current_slot;
    struct { evo_lsfg_cb_key_t key; uint64_t gpu; } cbs[8];
    int n_cb = 0;

    if (g_cs_ts_armed != (uint32_t)g_agc_dev.flip_arg || !g_cs_ts_pending[slot]) {
        if (agc_cs_timestamp(0) == 0) {
            g_cs_ts_armed = (uint32_t)g_agc_dev.flip_arg;
            g_cs_ts_pending[slot] = 1;
        }
    }

    for (int i = 0; i < n; ++i) {
        const evo_lsfg_disp_t *d = &list[i];
        const evo_lsfg_pass_t *p = &g_lsfg.pack.passes[d->pass];
        evo_agc_transient_slice_t tab;
        const size_t tab_bytes = p->table_dwords ? p->table_dwords * 4u : 16u;
        if (evo_agc_transient_ring_alloc(ring, slot, tab_bytes, 64, &tab) != EVO_AGC_TRANSIENT_OK) {
            g_agc_dev.ring_alloc_fail++;
            return -1;
        }
        uint32_t *t = (uint32_t *)tab.cpu;
        memset(t, 0, tab_bytes);
        int k = 0;
        for (int b = 0; b < p->n_bindings; ++b) {
            for (int c = 0; c < p->bind[b].count; ++c, ++k) {
                if (k >= d->n || d->d[k].kind != p->bind[b].kind) {
                    evo_boot_log("lsfg: %s descriptor %d: graph has kind %d, pack wants %d",
                                 p->name, k, k < d->n ? d->d[k].kind : -1, p->bind[b].kind);
                    return -2;
                }
                const uint32_t step = (p->bind[b].kind == EVO_LSFG_BIND_TEXTURE ||
                                       p->bind[b].kind == EVO_LSFG_BIND_STORAGE) ? 8u : 4u;
                uint32_t *slot_dw = t + p->bind[b].offset_dw + (uint32_t)c * step;
                int rc = 0;
                switch (d->d[k].kind) {
                case EVO_LSFG_BIND_CBUFFER: {
                    int j = 0;
                    while (j < n_cb && memcmp(&cbs[j].key, &d->cb, sizeof(d->cb)) != 0)
                        ++j;
                    if (j == n_cb) {
                        evo_agc_transient_slice_t cs;
                        if (n_cb >= 8 ||
                            evo_agc_transient_ring_alloc(ring, slot, sizeof(evo_lsfg_constants_t),
                                                         256, &cs) != EVO_AGC_TRANSIENT_OK)
                            return -1;
                        evo_lsfg_constants((evo_lsfg_constants_t *)cs.cpu, &g_lsfg.graph,
                                           d->cb, phase, 0);
                        cbs[n_cb].key = d->cb;
                        cbs[n_cb].gpu = cs.gpu_addr;
                        n_cb++;
                    }
                    rc = evo_agc_build_constant_vsharp(slot_dw, cbs[j].gpu,
                                                       sizeof(evo_lsfg_constants_t));
                    break;
                }
                case EVO_LSFG_BIND_SAMPLER:
                    rc = evo_agc_build_ssharp_border(slot_dw, d->d[k].ref);
                    break;
                default:
                    rc = agc_lsfg_tsharp(slot_dw, d->d[k].ref);
                    break;
                }
                if (rc != 0) {
                    evo_boot_log("lsfg: %s descriptor %d (kind %d ref %d) rejected",
                                 p->name, k, d->d[k].kind, d->d[k].ref);
                    return -3;
                }
            }
        }
        if (k != d->n) {
            evo_boot_log("lsfg: %s: graph gives %d descriptors, pack has %d", p->name, d->n, k);
            return -2;
        }
        const uint64_t tables[1] = { tab.gpu_addr };
        if (agc_dispatch(&g_lsfg.pipe[d->pass], tables, 1, d->gx, d->gy, 1) != 0 ||
            agc_cs_barrier() != 0)
            return -4;
    }
    agc_cs_timestamp(1);
    return 0;
}

/* Once per new real frame (the pair A,B just completed with B). */
static int agc_lsfg_run_analysis(uint32_t sw, uint32_t sh)
{
    if (agc_lsfg_prepare(sw, sh) != 0)
        return -1;
    /* The YUV pass rendered B; make it visible to the compute reads. */
    if (agc_cs_barrier() != 0) {
        agc_lsfg_fail("barrier probe failed");
        return -1;
    }
    const int n = evo_lsfg_analysis(&g_lsfg.graph, g_lsfg.frame, g_lsfg.list, 128);
    int rc = n > 0 ? agc_lsfg_emit(g_lsfg.list, n, 0.0f) : -5;
    if (rc != 0) {
        evo_boot_log("lsfg: analysis rc=%d (n=%d)", rc, n);
        agc_lsfg_fail("analysis");
        return -1;
    }
    g_lsfg.last = g_lsfg.frame++;
    g_lsfg.have_analysis = 1;
    g_lsfg.pair_idx++;

    /* Media clock. The player releases a frame on the first vsync at or
     * after its pts, so arrivals are on time or up to a vsync LATE, never
     * early: the clock follows their earliest edge. An arrival earlier than
     * the clock predicts moves the clock up at once; a late one lets it drift
     * back slowly. (Locking to the average put the clock half a vsync late:
     * every on-time frame then gave t < 0, a hold and a jump - 26 of them per
     * 2 s on hardware.) Re-lock outright on a big miss (start, seek, stall). */
    {
        const int64_t now = agc_lsfg_vsync_us();
        const int64_t pts_b = g_agc_dev.interp.pts_b;
        const int64_t pred = g_lsfg.clk_pts + (now - g_lsfg.clk_cpu);
        const int64_t err = pts_b - pred;
        if (!g_lsfg.clk_ok || err > 150000 || err < -150000) {
            g_lsfg.clk_pts = pts_b;
            g_lsfg.clk_cpu = now;
            g_lsfg.clk_ok = 1;
        } else if (err > 0) {
            g_lsfg.clk_pts += err;          /* earlier than predicted: move up */
        } else {
            g_lsfg.clk_pts += err / 32;     /* late: drift back slowly */
        }
    }
    return 0;
}

/* Every vsync while the pair is resident. */
static int agc_lsfg_run_synth(const agc_interp_plan_t *ipl, const agc_up_plan_t *upl)
{
    /* /mnt/usb0/evo_lsfg_t: a fixed phase (debug), re-read about every 2 s. */
    static float s_t_override = -2.0f;
    static int s_t_calls;
    if (s_t_override < -1.5f || ++s_t_calls >= 120) {
        s_t_calls = 0;
        float v = -1.0f;
        FILE *f = fopen("/mnt/usb0/evo_lsfg_t", "r");
        if (f) {
            if (fscanf(f, "%f", &v) != 1)
                v = -1.0f;
            fclose(f);
        }
        if (v != s_t_override && s_t_override > -1.5f)
            evo_boot_log("lsfg: phase override %.3f", (double)v);
        s_t_override = v;
    }
    const int forced_t = s_t_override >= 0.0f && s_t_override <= 1.0f;

    /* The presentation clock's phase is coarse: it holds one value for all
     * 2-3 vsyncs of a source frame (seen on hardware: 0.605, 0.605, 0.628,
     * 0.628 ...), so every generated frame of a pair came out the same. A
     * per-call counter fixed that but stuttered: it clamped whenever frames
     * arrived off its rhythm (holds, jumps, even a step backwards in a
     * captured pan). So: a media clock of our own on the CPU's monotonic
     * clock, nudged toward each new frame's arrival (agc_lsfg_clock_lock), and
     * t = (now - pts_B) / (pts_B - pts_A): frame A shows as B arrives and
     * the picture reaches B one frame duration later. */
    float cad = ipl->phase;
    {
        const int64_t dur = g_agc_dev.interp.pts_b - g_agc_dev.interp.pts_a;
        if (dur >= 8000 && dur <= 120000 && g_lsfg.clk_ok) {
            const int64_t now = agc_lsfg_vsync_us();
            const double m = (double)g_lsfg.clk_pts + (double)(now - g_lsfg.clk_cpu);
            double tt = (m - (double)g_agc_dev.interp.pts_b) / (double)dur;
            if (tt < 0.0) {
                tt = 0.0;
                g_lsfg.clamp_lo++;
            } else if (tt > 1.0) {
                tt = 1.0;
                g_lsfg.clamp_hi++;
            }
            cad = (float)tt;
        }
    }
    const float t = forced_t ? s_t_override : cad;

    /* Cadence trace: 40 consecutive vsyncs' phase and pair, once. */
    static int s_trace_n = -1;
    static char s_trace[40][24];
    if (s_trace_n < 0 && g_lsfg.synth_runs > 600u)
        s_trace_n = 0;
    if (s_trace_n >= 0 && s_trace_n < 40) {
        snprintf(s_trace[s_trace_n], sizeof(s_trace[0]), "%.3f/%lld", (double)t,
                 (long long)((g_agc_dev.interp.pts_b / 1000) % 100000));
        if (++s_trace_n == 40) {
            char line[1024];
            size_t at = 0;
            for (int i = 0; i < 40 && at + 26 < sizeof(line); ++i)
                at += (size_t)snprintf(line + at, sizeof(line) - at, "%s ", s_trace[i]);
            evo_boot_log("lsfg cadence (phase/pts_b ms): %s", line);
        }
    }
    if (!g_lsfg.graph_ok || !g_lsfg.have_analysis || (!forced_t && t >= 0.999f))
        return agc_interp_present_single(g_agc_dev.interp.resident_slot_b, ipl, upl);
    if (!forced_t && t <= 0.001f)
        return agc_interp_present_single(g_agc_dev.interp.resident_slot_a, ipl, upl);
    if (agc_cs_barrier() != 0)
        return -1;
    const int n = evo_lsfg_synthesis(&g_lsfg.graph, g_lsfg.last, g_lsfg.list, 128);
    int rc = n > 0 ? agc_lsfg_emit(g_lsfg.list, n, t) : -5;
    if (rc != 0) {
        evo_boot_log("lsfg: synthesis rc=%d (n=%d)", rc, n);
        agc_lsfg_fail("synthesis");
        return agc_interp_present_single(g_agc_dev.interp.resident_slot_b, ipl, upl);
    }
    if (++g_lsfg.synth_runs == 1u)
        evo_boot_log("lsfg: first generated frame t=%.3f (%d dispatches)", (double)t, n);
    if (g_lsfg.synth_runs == 60u && !g_lsfg_dump_armed)
        g_lsfg_dump_armed = 1;

    /* /mnt/usb0/evo_lsfg_view: 1 gamma[6].out, 2 delta[2].out1, 3 delta[2].out2,
     * 4 alpha[0].out0, 5 beta.t1 - shown instead of the generated frame. */
    static int s_view = -1, s_view_calls;
    if (s_view < 0 || ++s_view_calls >= 120) {
        s_view_calls = 0;
        int v = 0;
        FILE *f = fopen("/mnt/usb0/evo_lsfg_view", "r");
        if (f) {
            if (fscanf(f, "%d", &v) != 1)
                v = 0;
            fclose(f);
        }
        if (v != s_view && s_view >= 0)
            evo_boot_log("lsfg: view %d", v);
        s_view = v;
    }
    agc_up_surface_t out;
    memset(&out, 0, sizeof(out));
    out.addr = (uint64_t)(uintptr_t)g_lsfg.mem + g_lsfg.out_offset;
    out.width = ipl->src_w;
    out.height = ipl->src_h;
    /* The views sample through tiled descriptors; the LSFG images are linear
     * now, so they are off (the raw dump replaces them). */
    if (0 && s_view >= 1 && s_view <= 5) {
        const evo_lsfg_graph_t *g = &g_lsfg.graph;
        const int ids[6] = { 0, g->gamma[6].out, g->delta[2].out1, g->delta[2].out2,
                             g->alpha[0].out[g_lsfg.last % 3u][0], g->beta.t1[0] };
        const evo_lsfg_image_t *im = &g->img[ids[s_view]];
        out.addr = (uint64_t)(uintptr_t)g_lsfg.mem + im->offset;
        out.width = im->w;
        out.height = im->h;
        out.fp16 = im->fmt == EVO_LSFG_FMT_RGBA16F;
        agc_interp_plan_t vp = *ipl;
        vp.src_w = im->w;
        vp.src_h = im->h;
        return agc_interp_present_surface(&out, &vp, NULL);
    }
    return agc_interp_present_surface(&out, ipl, upl);
}

/* ---- #376 LSFG debug: statistics of the intermediate images ------------- */

static float agc_half_to_float(uint16_t h)
{
    const uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
    uint32_t bits;
    if (e == 0u)
        bits = s;                                  /* zero / denormal -> 0 */
    else if (e == 31u)
        bits = s | 0x7f800000u | (m << 13);        /* inf / nan */
    else
        bits = s | ((e + 112u) << 23) | (m << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

/* Sampled statistics of one image (tiling does not matter for these). */
static void agc_lsfg_stat(const char *tag, int id)
{
    const evo_lsfg_graph_t *g = &g_lsfg.graph;
    uint64_t off, bytes, px;
    uint32_t w = g->src_w, pitch = 0;
    int fmt;
    const uint8_t *base = g_lsfg.mem;
    if (id == EVO_LSFG_REF_OUT || id == EVO_LSFG_REF_PREV || id == EVO_LSFG_REF_CURR) {
        off = g_lsfg.out_offset;
        if (id != EVO_LSFG_REF_OUT) {
            const int slot = id == EVO_LSFG_REF_PREV ? g_agc_dev.interp.resident_slot_a
                                                     : g_agc_dev.interp.resident_slot_b;
            base = (const uint8_t *)(uintptr_t)up_surface(slot, g->src_w, g->src_h, 0).addr;
            off = 0;
        }
        px = (uint64_t)g->src_w * g->src_h;
        fmt = EVO_LSFG_FMT_RGBA8;
        bytes = px * 4u;
    } else {
        const evo_lsfg_image_t *im = &g->img[id];
        off = im->offset;
        fmt = im->fmt;
        px = (uint64_t)im->w * im->h;
        w = im->w;
        pitch = im->pitch;
        bytes = im->bytes;
    }
    const uint8_t *p = base + off;
    evo_agc_runtime_cache_flush(p, (size_t)bytes);
    const uint32_t bpp = fmt == EVO_LSFG_FMT_R8 ? 1u : fmt == EVO_LSFG_FMT_RGBA8 ? 4u : 8u;
    /* Linear images: visit real pixels only (row padding skipped). The
     * tiled ones (frames, OUT): every pixel-sized cell of the footprint. */
    const uint64_t n = px;
    const uint64_t step = n > 65536u ? n / 65536u : 1u;
    double sum[4] = {0}, mn[4], mx[4];
    uint64_t cnt = 0, zero = 0, nan = 0;
    for (int c = 0; c < 4; ++c) { mn[c] = 1e30; mx[c] = -1e30; }
    for (uint64_t i = 0; i < n; i += step) {
        double v[4] = {0};
        int nc = 1;
        const uint64_t at = pitch ? (i / w) * pitch + (i % w) * bpp : i * bpp;
        if (bpp == 1u) {
            v[0] = p[at];
        } else if (bpp == 4u) {
            nc = 4;
            for (int c = 0; c < 4; ++c) v[c] = p[at + (uint64_t)c];
        } else {
            nc = 4;
            const uint16_t *h = (const uint16_t *)(p + at);
            for (int c = 0; c < 4; ++c) {
                float f = agc_half_to_float(h[c]);
                if (f != f || f > 65504.0f || f < -65504.0f) { nan++; f = 0.0f; }
                v[c] = f;
            }
        }
        int allz = 1;
        for (int c = 0; c < nc; ++c) {
            sum[c] += v[c];
            if (v[c] < mn[c]) mn[c] = v[c];
            if (v[c] > mx[c]) mx[c] = v[c];
            if (v[c] != 0.0) allz = 0;
        }
        zero += (uint64_t)allz;
        cnt++;
    }
    if (!cnt)
        return;
    if (bpp == 1u)
        evo_boot_log("lsfg stat %-10s r8    mean=%.1f min=%.0f max=%.0f zero=%.0f%%",
                     tag, sum[0] / cnt, mn[0], mx[0], 100.0 * zero / cnt);
    else
        evo_boot_log("lsfg stat %-10s %s mean=%.3g/%.3g/%.3g/%.3g range=[%.3g,%.3g] zero=%.0f%% nan=%llu",
                     tag, bpp == 4u ? "rgba8" : "fp16 ",
                     sum[0] / cnt, sum[1] / cnt, sum[2] / cnt, sum[3] / cnt,
                     mn[0] < mn[1] ? mn[0] : mn[1], mx[0] > mx[1] ? mx[0] : mx[1],
                     100.0 * zero / cnt, (unsigned long long)nan);
}

/* One linear image, raw, to the USB stick: "LSFD", w, h, fmt, pitch, rows. */
static void agc_lsfg_write_raw(const char *tag, int id)
{
    const evo_lsfg_image_t *im = &g_lsfg.graph.img[id];
    char path[64];
    snprintf(path, sizeof(path), "/mnt/usb0/lsfgd_%s.raw", tag);
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    const uint32_t hdr[5] = { 0x4446534cu, im->w, im->h, im->fmt, im->pitch };
    fwrite(hdr, sizeof(hdr), 1, f);
    fwrite(g_lsfg.mem + im->offset, 1, (size_t)im->bytes, f);
    fclose(f);
}

/* mip[0] (linear R8, the current frame's luma at flow size) as text. */
static void agc_lsfg_thumb(int id)
{
    static const char ramp[] = " .:-=+*#%@";
    const evo_lsfg_image_t *im = &g_lsfg.graph.img[id];
    const uint32_t pitch = im->pitch;
    const uint8_t *p = g_lsfg.mem + im->offset;
    for (int y = 0; y < 12; ++y) {
        char row[41];
        for (int x = 0; x < 40; ++x)
            row[x] = ramp[(p[(uint64_t)(y * im->h / 12u) * pitch + x * im->w / 40u] * 9u) / 255u];
        row[40] = 0;
        evo_boot_log("lsfg mip0 |%s|", row);
    }
}

static void agc_lsfg_dump(void)
{
    if (g_lsfg_dump_armed != 1)
        return;
    g_lsfg_dump_armed = 2;
    const evo_lsfg_graph_t *g = &g_lsfg.graph;
    const int f3 = (int)(g_lsfg.last % 3u);
    char tag[16];
    evo_boot_log("lsfg dump: frame=%llu (f%%3=%d)", (unsigned long long)g_lsfg.last, f3);
    for (int l = 0; l < 7; ++l) {
        snprintf(tag, sizeof(tag), "mip%d", l);
        agc_lsfg_stat(tag, g->mip[l]);
    }
    agc_lsfg_thumb(g->mip[0]);
    agc_lsfg_stat("a0.t1", g->alpha[0].t1[0]);
    agc_lsfg_stat("a0.t2", g->alpha[0].t2[0]);
    agc_lsfg_stat("a0.t3", g->alpha[0].t3[0]);
    for (int k = 0; k < 4; ++k) {
        snprintf(tag, sizeof(tag), "a0.out%d", k);
        agc_lsfg_stat(tag, g->alpha[0].out[f3][k]);
    }
    agc_lsfg_stat("a6.out0", g->alpha[6].out[f3][0]);
    agc_lsfg_stat("b.t1", g->beta.t1[0]);
    agc_lsfg_stat("b.t2", g->beta.t2[0]);
    for (int k = 0; k < 6; ++k) {
        snprintf(tag, sizeof(tag), "b.out%d", k);
        agc_lsfg_stat(tag, g->beta.out[k]);
    }
    for (int i = 0; i < 7; ++i) {
        snprintf(tag, sizeof(tag), "g%d.t1", i);
        agc_lsfg_stat(tag, g->gamma[i].t1[0]);
        snprintf(tag, sizeof(tag), "g%d.out", i);
        agc_lsfg_stat(tag, g->gamma[i].out);
    }
    for (int k = 0; k < 3; ++k) {
        snprintf(tag, sizeof(tag), "d%d.out1", k);
        agc_lsfg_stat(tag, g->delta[k].out1);
        snprintf(tag, sizeof(tag), "d%d.out2", k);
        agc_lsfg_stat(tag, g->delta[k].out2);
    }
    /* Raw copies to the stick for a look on the PC (tools: output/lsfg-research). */
    agc_lsfg_write_raw("mip0", g->mip[0]);
    agc_lsfg_write_raw("mip3", g->mip[3]);
    agc_lsfg_write_raw("a0t1_0", g->alpha[0].t1[0]);
    agc_lsfg_write_raw("a0t2_0", g->alpha[0].t2[0]);
    agc_lsfg_write_raw("a0t3_0", g->alpha[0].t3[0]);
    for (int k = 0; k < 4; ++k) {
        snprintf(tag, sizeof(tag), "a0out%d", k);
        agc_lsfg_write_raw(tag, g->alpha[0].out[f3][k]);
    }
    agc_lsfg_write_raw("a2out0", g->alpha[2].out[f3][0]);
    agc_lsfg_write_raw("bt1_0", g->beta.t1[0]);
    agc_lsfg_write_raw("bt2_0", g->beta.t2[0]);
    agc_lsfg_write_raw("bout0", g->beta.out[0]);
    agc_lsfg_write_raw("bout2", g->beta.out[2]);
    agc_lsfg_write_raw("g0out", g->gamma[0].out);
    agc_lsfg_write_raw("g3out", g->gamma[3].out);
    agc_lsfg_write_raw("g6t1_0", g->gamma[6].t1[0]);
    agc_lsfg_write_raw("g6t2_0", g->gamma[6].t2[0]);
    agc_lsfg_write_raw("g6out", g->gamma[6].out);
    agc_lsfg_write_raw("d2out1", g->delta[2].out1);
    agc_lsfg_write_raw("d2out2", g->delta[2].out2);
    evo_boot_log("lsfg dump: raw images written to /mnt/usb0/lsfgd_*.raw");
    agc_lsfg_stat("PREV(A)", EVO_LSFG_REF_PREV);
    agc_lsfg_stat("CURR(B)", EVO_LSFG_REF_CURR);
    agc_lsfg_stat("OUT", EVO_LSFG_REF_OUT);
    evo_boot_log_flush();
}

static int agc_interp_present_surface(const agc_up_surface_t *surf_in,
                                      const agc_interp_plan_t *ipl, const agc_up_plan_t *upl)
{
    static const float full[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const uint32_t sw = ipl->src_w, sh = ipl->src_h;
    agc_up_surface_t surf = *surf_in;
    const agc_up_tex_t tex = up_tex(&surf, 1);
    const agc_up_tex_t tex3[3] = { tex, tex, tex };
    float params[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    int rc = 0;

    if (upl) {
        agc_up_surface_t l0 = up_surface(UP_SLOT_L0, sw, sh, 0);
        g_agc_dev.up.net_valid = 0;
        rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_WARP, &l0, 0, 0,
                                (int)sw, (int)sh, full, params, tex3, 3);
        if (rc == 0) {
            evo_agc_flush_color_target();
            rc = agc_upscale_run(upl, EVO_AGC_PIPE_INTERP_WARP, 0, 0, 0, INT64_MIN);
        }
    } else {
        agc_up_surface_t scan;
        memset(&scan, 0, sizeof(scan));
        scan.scanout = 1;
        rc = agc_up_pass_params(EVO_AGC_PIPE_INTERP_WARP, &scan,
                                ipl->x0, ipl->y0, ipl->x1 - ipl->x0, ipl->y1 - ipl->y0,
                                ipl->uv, params, tex3, 3);
        agc_up_restore_scanout();
    }
    return rc;
}

/* The per-vsync step for a resident pair: LSFG synthesis or the built-in warp. */
static int agc_interp_pair(const agc_interp_plan_t *ipl, const agc_up_plan_t *upl)
{
    return ipl->lsfg ? agc_lsfg_run_synth(ipl, upl) : agc_interp_run_warp(ipl, upl);
}

/* ---- HDR peak mapping ------------------------------------------------- */
static int g_hdr_peak_nits = 0;        /* the panel peak, 0 = off */
static int g_hdr_static_peak_nits = 0; /* the open stream's MaxCLL / mastering peak */
static int g_hdr_map_mode = 0;         /* last frame: 0 passthrough, 1 static, 2 DV */
static evo_dovi_params g_hdr_static_params;
static evo_dovi_params g_dovi_scratch;

void evo_agc_runtime_set_hdr_peak(int nits)
{
    if (nits < 0) nits = 0;
    if (nits > 10000) nits = 10000;
    if (nits != g_hdr_peak_nits)
        evo_boot_log("agc hdr: peak mapping %s (%d nits)", nits ? "on" : "off", nits);
    g_hdr_peak_nits = nits;
}

int evo_agc_runtime_get_hdr_peak(void) { return g_hdr_peak_nits; }

void evo_agc_runtime_set_hdr_static_peak(int nits)
{
    if (nits < 0 || nits > 10000) nits = 0;
    g_hdr_static_peak_nits = nits;
}

int evo_agc_runtime_hdr_map_mode(void) { return g_hdr_map_mode; }

int evo_agc_blit_yuv(const uint8_t *y,  int y_pitch,
                      const uint8_t *uv, int uv_pitch,
                      const uint8_t *u,  int u_pitch,
                      const uint8_t *v,  int v_pitch,
                      int coded_w, int coded_h,
                      int disp_w, int disp_h, float sample_aspect,
                      int view_mode, int ten_bit, int color_trc, int color_space,
                      int is_direct, int64_t pts_us, const void *dovi)
{
    if (!g_agc_dev.initialized || !y || y_pitch <= 0 || coded_w <= 0 || coded_h <= 0)
        return -1;
    const int planar = (uv == NULL);
    if (planar ? (!u || !v) : (uv == NULL))
        return -1;

    evo_agc_runtime_frame_begin();

    const uint32_t slot = g_agc_dev.current_slot;
    evo_agc_transient_ring_t *ring = &g_agc_dev.transient_ring;

    /* HDR is the transfer, not the bit depth: 8-bit HEVC does carry HLG
     * (a broadcast 4K HLG channel, hardware 2026-09-28). */
    const int hdr_src = (color_trc == 16 || color_trc == 18);
    g_agc_dev.last_video_trc = hdr_src ? color_trc : 1;

    /*
     * Dolby Vision rides the 10-bit two-plane layout (P010, or planar
     * interleaved to RG16) with its RPU constants after the textures. Two
     * kinds arrive here: a Profile 5 picture that must be reshaped, and a
     * profile 7/8 base layer (plain HDR10) whose RPU only lends its per-shot
     * L1 peak to the HDR peak mapping.
     */
    int peak_map = 0;            /* bind the PQ_DYN pipeline with `dovi` */
    g_hdr_map_mode = 0;
    if (dovi && ten_bit) {
        const evo_dovi_params *dp = (const evo_dovi_params *)dovi;
        const int map_only = dp->lohi[2][3] == EVO_DOVI_KIND_MAP_ONLY;
        const int can_map = g_hdr_peak_nits > 0 && g_agc_dev.is_hdr &&
                            g_agc_dev.current_layer_target == NULL;
        g_dovi_scratch = *dp;
        g_dovi_scratch.lohi[1][3] = can_map ? (float)g_hdr_peak_nits : 0.0f;
        if (can_map && !(g_dovi_scratch.lohi[0][3] > 0.0f) && g_hdr_static_peak_nits > 0)
            g_dovi_scratch.lohi[0][3] = (float)g_hdr_static_peak_nits;
        if (map_only) {
            if (can_map && g_dovi_scratch.lohi[0][3] > (float)g_hdr_peak_nits &&
                g_agc_dev.pipelines[EVO_AGC_PIPE_VIDEO_HDR_PQ_DYN].valid) {
                peak_map = 1;
                g_hdr_map_mode = 2;
                dovi = &g_dovi_scratch;
            } else {
                dovi = NULL;     /* plain HDR10 path below */
            }
        } else {
            if (can_map && g_dovi_scratch.lohi[0][3] > (float)g_hdr_peak_nits)
                g_hdr_map_mode = 2;
            dovi = &g_dovi_scratch;
        }
    }
    if (!peak_map && !dovi && ten_bit && color_trc == 16 && g_hdr_peak_nits > 0 &&
        g_agc_dev.is_hdr && g_agc_dev.current_layer_target == NULL &&
        g_hdr_static_peak_nits > g_hdr_peak_nits &&
        g_agc_dev.pipelines[EVO_AGC_PIPE_VIDEO_HDR_PQ_DYN].valid) {
        /* HDR10 with a known static peak above the panel's */
        memset(&g_hdr_static_params, 0, sizeof g_hdr_static_params);
        g_hdr_static_params.lohi[0][3] = (float)g_hdr_static_peak_nits;
        g_hdr_static_params.lohi[1][3] = (float)g_hdr_peak_nits;
        g_hdr_static_params.lohi[2][3] = EVO_DOVI_KIND_MAP_ONLY;
        dovi = &g_hdr_static_params;
        peak_map = 1;
        g_hdr_map_mode = 1;
    }
    if (dovi && !peak_map && (!ten_bit || !g_agc_dev.pipelines[EVO_AGC_PIPE_VIDEO_DOVI].valid))
        dovi = NULL;

    /* 1. Select Pipeline */
    int pipe_id;
    if (peak_map) {
        pipe_id = EVO_AGC_PIPE_VIDEO_HDR_PQ_DYN;
    } else if (dovi) {
        pipe_id = EVO_AGC_PIPE_VIDEO_DOVI;
    } else if (ten_bit) {
        if (color_trc == 16)
            pipe_id = EVO_AGC_PIPE_VIDEO_HDR;
        else if (color_trc == 18)
            pipe_id = EVO_AGC_PIPE_VIDEO_HLG;
        else
            pipe_id = EVO_AGC_PIPE_VIDEO_P010_SDR;
    } else if (hdr_src &&
               g_agc_dev.pipelines[color_trc == 18 ? EVO_AGC_PIPE_NV12_HLG
                                                   : EVO_AGC_PIPE_NV12_HDR].valid) {
        pipe_id = (color_trc == 18) ? EVO_AGC_PIPE_NV12_HLG : EVO_AGC_PIPE_NV12_HDR;
    } else {
        /* A resize does not necessarily change the YUV matrix. */
        const int src_h = (disp_h > 0 && disp_h <= coded_h) ? disp_h : coded_h;
        const int p709 = planar ? EVO_AGC_PIPE_VIDEO_PLANAR_709 : EVO_AGC_PIPE_VIDEO_NV12_709;
        if (evo_sdr_use_709(color_space, src_h) && g_agc_dev.pipelines[p709].valid)
            pipe_id = p709;
        else
            pipe_id = planar ? EVO_AGC_PIPE_VIDEO_PLANAR : EVO_AGC_PIPE_VIDEO_NV12;
    }
    evo_agc_runtime_bind_pipeline(pipe_id);
    evo_agc_runtime_set_blend(EVO_AGC_BLEND_NONE);

    float sx, sy;
    pp_video_quad_scale(disp_w, disp_h, sample_aspect, g_agc_dev.width,
                        g_agc_dev.height, view_mode, &sx, &sy);

    const uint32_t src_w = (disp_w > 0 && disp_w <= coded_w) ? (uint32_t)disp_w : (uint32_t)coded_w;
    const uint32_t src_h = (disp_h > 0 && disp_h <= coded_h) ? (uint32_t)disp_h : (uint32_t)coded_h;

    agc_interp_plan_t interp_plan;
    const int interp_active = agc_motion_smoothing_plan(src_w, src_h, ten_bit || hdr_src, sx, sy, &interp_plan);

    agc_up_plan_t up_plan;
    /* a 10-bit or HDR source upscales through RGBA16F surfaces (up_plan.deep) */
    const int upscale = agc_upscale_plan(src_w, src_h, ten_bit || hdr_src, sx, sy, &up_plan);

    if (interp_active && pts_us == g_agc_dev.interp.pts_b && g_agc_dev.interp.have_b) {
        /* Resident frames Frame A and Frame B are already in GPU memory.
         * Run warp with the new vsync phase and present. */
        if (agc_interp_pair(&interp_plan, upscale ? &up_plan : NULL) == 0) {
            g_agc_dev.interp.this_frame = 1;
            evo_agc_runtime_note_draw();
            evo_agc_runtime_note_video_pts(pts_us);
            return 0;
        }
    }

    int target_slot = -1;
    if (interp_active) {
        if (!g_agc_dev.interp.have_a || pts_us < g_agc_dev.interp.pts_a ||
            (g_agc_dev.interp.pts_b >= 0 && pts_us - g_agc_dev.interp.pts_b > 200000)) {
            target_slot = g_agc_dev.interp.resident_slot_a;
            g_agc_dev.interp.pts_a = pts_us;
            g_agc_dev.interp.have_a = 1;
            g_agc_dev.interp.have_b = 0;
            g_agc_dev.interp.me_done = 0;
            /* And forget the old B timestamp. Leaving it behind deadlocks the
             * pair: this branch is the one that fires on a discontinuity, its
             * own test is `pts - pts_b > 200 ms`, and pts_b is only ever
             * written in the other branch - so after one seek every later
             * frame took this branch again, B was never refilled, and
             * smoothing quietly stopped for the rest of the session. */
            g_agc_dev.interp.pts_b = -1;
        } else {
            if (g_agc_dev.interp.have_b) {
                int tmp = g_agc_dev.interp.resident_slot_a;
                g_agc_dev.interp.resident_slot_a = g_agc_dev.interp.resident_slot_b;
                g_agc_dev.interp.resident_slot_b = tmp;
                g_agc_dev.interp.pts_a = g_agc_dev.interp.pts_b;
            }
            target_slot = g_agc_dev.interp.resident_slot_b;
            g_agc_dev.interp.pts_b = pts_us;
            g_agc_dev.interp.have_b = 1;
            g_agc_dev.interp.me_done = 0;
        }
    } else if (upscale) {
        target_slot = UP_SLOT_L0;
    }

    /* 2. Fullscreen viewport and scissor */
    if (target_slot < 0) {
        evo_agc_writer_set_viewport(&g_agc_dev.current_cb, alloc_transient_cx(12), 0.0f, 0.0f,
                                    (float)g_agc_dev.width, (float)g_agc_dev.height);
        evo_agc_writer_set_scissor(&g_agc_dev.current_cb, alloc_transient_cx(2), 0, 0,
                                   (uint32_t)g_agc_dev.width, (uint32_t)g_agc_dev.height);
        g_agc_dev.scissor_x = 0;
        g_agc_dev.scissor_y = 0;
        g_agc_dev.scissor_w = g_agc_dev.width;
        g_agc_dev.scissor_h = g_agc_dev.height;
    }

    /* 3. Compute VideoConstants (Crop & Aspect Scale) */
    struct {
        float crop[2];
        float scale[2];
        float black;    /* #119 Deep Blacks: floor, toe knee, toe slope */
        float knee;
        float slope;
        float pad;
    } constants;
    constants.black = k_deep_black[g_deep_black_mode][0];
    constants.knee  = k_deep_black[g_deep_black_mode][1];
    constants.slope = k_deep_black[g_deep_black_mode][2];
    constants.pad   = 0.0f;

    float cx = (disp_w > 0 && disp_w <= coded_w) ? (float)disp_w / (float)coded_w : 1.0f;
    float cy = (disp_h > 0 && disp_h <= coded_h) ? (float)disp_h / (float)coded_h : 1.0f;
    constants.crop[0] = cx;
    constants.crop[1] = cy;

    /* Into scratch surface the picture fills the viewport exactly. */
    constants.scale[0] = (target_slot >= 0) ? 1.0f : sx;
    constants.scale[1] = (target_slot >= 0) ? 1.0f : sy;

    /* Allocate VideoConstants in transient ring (64 bytes) */
    evo_agc_transient_slice_t const_slice;
    if (evo_agc_transient_ring_alloc(ring, slot, 64, 16, &const_slice) != EVO_AGC_TRANSIENT_OK)
        return -1;
    memcpy(const_slice.cpu, &constants, sizeof(constants));

    /* Build uniform buffer V# descriptor in transient ring (16 bytes) */
    evo_agc_transient_slice_t vsharp_slice;
    if (evo_agc_transient_ring_alloc(ring, slot, 16, 16, &vsharp_slice) != EVO_AGC_TRANSIENT_OK)
        return -1;
    evo_agc_build_constant_vsharp((uint32_t *)vsharp_slice.cpu, const_slice.gpu_addr, sizeof(constants));

    /* VS user SGPR (GS stage: compact register 0x8c).
     *
     * Slots come from the compiled pipeline's PAL metadata, never from
     * constants here - this used to hardcode the psbc layout (const buffer at
     * dword 2 plus an ngg_lds_layout at 3), and LLPC puts the constant table at
     * dword 1 with no ngg_lds entry at all. Writing a pointer to the wrong
     * dword is silent: the shader reads its crop/scale through an unset pointer
     * and the quad lands nowhere. */
    const evo_agc_user_data_layout_t vud =
        evo_agc_runtime_get_user_data_layout(pipe_id);
    if (!vud.vs_count || vud.vs_const_table_dword < 0 ||
        vud.ps_texture_table_dword < 0 || vud.vs_count > 16 || vud.ps_count > 16)
        return -1;

    uint32_t vs_user[16] = {0};
    vs_user[vud.vs_const_table_dword] = (uint32_t)vsharp_slice.gpu_addr;
    evo_agc_writer_set_user_data_gs(&g_agc_dev.current_cb, vs_user, vud.vs_count);

    /* 4. Prepare Texture Descriptors (T#) and Samplers (S#) */
    const uint32_t bpp = ten_bit ? 2u : 1u;
    uint32_t y_pitch_gpu = 0;
    uint64_t y_gpu = 0;
    if (stage_plane(ring, slot, y, y_pitch, coded_w, coded_h, bpp, is_direct, 0, pts_us,
                    &y_pitch_gpu, &y_gpu) != 0) {
        evo_boot_log("agc_blit_yuv: stage Y plane failed");
        evo_boot_log_flush();
        return -1;
    }

    evo_agc_transient_slice_t desc_slice;
    /* Select descriptors from the actual shader so that missing HDR
     * pipelines still fall back to the three-plane SDR layout. */
    if (planar && !ten_bit && pipe_id != EVO_AGC_PIPE_NV12_HDR && pipe_id != EVO_AGC_PIPE_NV12_HLG) {
        /* Planar 3-plane (SDR): 144 bytes descriptor table (3 * 48B) */
        if (evo_agc_transient_ring_alloc(ring, slot, 144, 16, &desc_slice) != EVO_AGC_TRANSIENT_OK) {
            evo_boot_log("agc_blit_yuv: desc_slice alloc failed");
            evo_boot_log_flush();
            return -1;
        }
        uint32_t *desc = (uint32_t *)desc_slice.cpu;
        memset(desc, 0, 144);

        uint32_t u_pitch_gpu = 0, v_pitch_gpu = 0;
        uint64_t u_gpu = 0, v_gpu = 0;
        uint32_t cw2 = (uint32_t)(coded_w / 2);
        uint32_t ch2 = (uint32_t)(coded_h / 2);
        if (stage_plane(ring, slot, u, u_pitch, cw2, ch2, 1u, is_direct, 1, pts_us,
                        &u_pitch_gpu, &u_gpu) != 0) {
            evo_boot_log("agc_blit_yuv: stage U plane failed");
            evo_boot_log_flush();
            return -1;
        }
        if (stage_plane(ring, slot, v, v_pitch, cw2, ch2, 1u, is_direct, 2, pts_us,
                        &v_pitch_gpu, &v_gpu) != 0) {
            evo_boot_log("agc_blit_yuv: stage V plane failed");
            evo_boot_log_flush();
            return -1;
        }

        /* Binding 0: Y plane */
        int r0 = evo_agc_build_tsharp_r8(desc + 0, y_gpu, (uint32_t)coded_w, (uint32_t)coded_h, y_pitch_gpu);
        evo_agc_build_ssharp(desc + 8, 1, 1);

        /* Binding 1: U plane (offset 48 = 12 dwords) */
        int r1 = evo_agc_build_tsharp_r8(desc + 12, u_gpu, cw2, ch2, u_pitch_gpu);
        evo_agc_build_ssharp(desc + 20, 1, 1);

        /* Binding 2: V plane (offset 96 = 24 dwords) */
        int r2 = evo_agc_build_tsharp_r8(desc + 24, v_gpu, cw2, ch2, v_pitch_gpu);
        evo_agc_build_ssharp(desc + 32, 1, 1);

        if (r0 != 0 || r1 != 0 || r2 != 0) {
            evo_boot_log("agc_blit_yuv: build tsharp failed rc=%d/%d/%d", r0, r1, r2);
            evo_boot_log_flush();
            return -1;
        }
    } else {
        /* NV12 / P010 2-plane: 96 bytes descriptor table (2 * 48B).
         * Planar HDR uses interleaved RG8 or RG16 chroma.
         * Dolby Vision appends the DoviParams V# at dword 24 (112 bytes). */
        const size_t desc_bytes = dovi ? 112u : 96u;
        if (evo_agc_transient_ring_alloc(ring, slot, desc_bytes, 16, &desc_slice) != EVO_AGC_TRANSIENT_OK) {
            evo_boot_log("agc_blit_yuv: 2-plane desc_slice alloc failed");
            evo_boot_log_flush();
            return -1;
        }
        uint32_t *desc = (uint32_t *)desc_slice.cpu;
        memset(desc, 0, desc_bytes);

        if (dovi) {
            evo_agc_transient_slice_t dv_slice;
            if (evo_agc_transient_ring_alloc(ring, slot, sizeof(evo_dovi_params), 256,
                                             &dv_slice) != EVO_AGC_TRANSIENT_OK) {
                evo_boot_log("agc_blit_yuv: dovi params alloc failed");
                evo_boot_log_flush();
                return -1;
            }
            memcpy(dv_slice.cpu, dovi, sizeof(evo_dovi_params));
            evo_agc_build_constant_vsharp(desc + 24, dv_slice.gpu_addr, sizeof(evo_dovi_params));
        }

        uint32_t uv_pitch_gpu = 0;
        uint64_t uv_gpu = 0;
        uint32_t cw2 = (uint32_t)(coded_w / 2);
        uint32_t ch2 = (uint32_t)(coded_h / 2);

        if (planar) {
            if (stage_planar_uv(ring, slot, ten_bit, u, u_pitch, v, v_pitch,
                                cw2, ch2, pts_us, &uv_pitch_gpu, &uv_gpu) != 0) {
                evo_boot_log("agc_blit_yuv: stage planar UV failed");
                evo_boot_log_flush();
                return -1;
            }
        } else {
            uint32_t uv_bpp = bpp * 2u;
            if (stage_plane(ring, slot, uv, uv_pitch, cw2, ch2, uv_bpp, is_direct, 1, pts_us,
                            &uv_pitch_gpu, &uv_gpu) != 0) {
                evo_boot_log("agc_blit_yuv: stage UV plane failed");
                evo_boot_log_flush();
                return -1;
            }
        }

        /* Binding 0: Y plane */
        int r0 = ten_bit ? evo_agc_build_tsharp_r16(desc + 0, y_gpu, (uint32_t)coded_w, (uint32_t)coded_h, y_pitch_gpu)
                         : evo_agc_build_tsharp_r8(desc + 0, y_gpu, (uint32_t)coded_w, (uint32_t)coded_h, y_pitch_gpu);
        evo_agc_build_ssharp(desc + 8, 1, 1);

        /* Binding 1: UV plane (offset 48 = 12 dwords) */
        int r1 = ten_bit ? evo_agc_build_tsharp_rg16(desc + 12, uv_gpu, cw2, ch2, uv_pitch_gpu)
                         : evo_agc_build_tsharp_rg8(desc + 12, uv_gpu, cw2, ch2, uv_pitch_gpu);
        evo_agc_build_ssharp(desc + 20, 1, 1);

        if (r0 != 0 || r1 != 0) {
            evo_boot_log("agc_blit_yuv: build 2-plane tsharp failed rc=%d/%d", r0, r1);
            evo_boot_log_flush();
            return -1;
        }
    }

    /* PS user SGPR (PS stage: compact register 0x0c) - same derivation. */
    uint32_t ps_user[16] = {0};
    ps_user[vud.ps_texture_table_dword] = (uint32_t)desc_slice.gpu_addr;
    evo_agc_writer_set_user_data_ps(&g_agc_dev.current_cb, ps_user, vud.ps_count);

    /* switch to target scratch surface only now, after every early return above */
    if (target_slot >= 0) {
        /* interpolation is 8-bit only, so a deep target is always the upscaler's L0 */
        agc_up_surface_t dst_surf = up_surface(target_slot, src_w, src_h,
                                               !interp_active && up_plan.deep);
        if (agc_up_bind_target(&dst_surf, 0, 0, (int)src_w, (int)src_h) != 0) {
            agc_up_restore_scanout();
            return -1;
        }
    }

    /* 5. Dispatch hardware quad draw call with pipeline draw modifier */
    evo_agc_writer_draw_index_modifier(&g_agc_dev.current_cb, 6, g_agc_dev.quad_indices,
                                      g_agc_dev.pipelines[pipe_id].draw_modifier);
    evo_agc_runtime_note_draw();

    if (target_slot >= 0) {
        evo_agc_flush_color_target();
    }

    if (interp_active) {
        if (g_agc_dev.interp.have_a && g_agc_dev.interp.have_b) {
            if (!g_agc_dev.interp.me_done) {
                if (interp_plan.lsfg)
                    agc_lsfg_run_analysis(src_w, src_h);
                else
                    agc_interp_run_me(src_w, src_h, interp_plan.mode);
                g_agc_dev.interp.me_done = 1;
            }
            if (agc_interp_pair(&interp_plan, upscale ? &up_plan : NULL) != 0)
                return -1;
            g_agc_dev.interp.this_frame = 1;
        } else {
            /* Only Frame A is ready */
            if (agc_interp_present_single(g_agc_dev.interp.resident_slot_a,
                                          &interp_plan, upscale ? &up_plan : NULL) != 0)
                return -1;
        }
    } else if (upscale) {
        if (agc_upscale_run(&up_plan, pipe_id, ten_bit, color_trc, dovi != NULL, pts_us) != 0)
            return -1;
    }

    /* This buffer now holds this frame; the render loop stops redrawing the
     * quad until the buffer it is about to draw into holds something else. */
    evo_agc_runtime_note_video_pts(pts_us);
    return 0;
}
