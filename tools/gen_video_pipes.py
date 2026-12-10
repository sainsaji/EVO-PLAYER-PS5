#!/usr/bin/env python3
"""Generate the four video .pipe files from their shared vertex stage.

All four video pipelines draw the same fullscreen quad and differ only in the
fragment stage, so the vertex shader and the [ResourceMapping] skeleton live
here once rather than being copy-pasted four ways.

Two things differ from the UI pipeline and are easy to get wrong:

  * The vertex stage takes NO vertex buffer - it builds the quad from
    gl_VertexIndex - so there is no IndirectUserDataVaPtr node and no
    [VertexInputState] block. build_agc_pipes.py therefore has to tolerate a
    missing vertex-buffer table rather than failing the build.
  * The fragment samplers move to set 1. The vertex stage already uses
    set 0 binding 0 for its uniform block, and a fragment sampler at the same
    set+binding would collide.

Run inside the amdllpc image, then compile with tools/build_agc_pipes.py.
"""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHADER_DIR = ROOT / "projects/evoplayer/shaders/agc"

VS = """#version 450

layout(set = 0, binding = 0, std140) uniform VideoConstants {
    vec2 uCrop;
    vec2 uScale;
    float uBlack;   /* Deep Blacks (#119): floor, toe knee, toe slope. All 0 = off. */
    float uKnee;
    float uSlope;
    float uDeband;  /* deband strength: 0 off, 1 low, 2 high (std140 offset 28) */
} video;

layout(location = 0) out vec2 vUV;
layout(location = 1) flat out vec3 vDeep;
layout(location = 3) flat out float vDeband;

void main() {
    vec2 p = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    vUV = vec2(p.x, 1.0 - p.y) * video.uCrop;
    vDeep = vec3(video.uBlack, video.uKnee, video.uSlope);
    vDeband = video.uDeband;
    gl_Position = vec4((p * 2.0 - 1.0) * video.uScale, 0.0, 1.0);
}
"""

# Deep Blacks (#119). The fragment stage cannot see the vertex uniform block, so
# the vertex stage forwards the three parameters as a flat varying. Applied to
# the final encoded colour of every SDR-output pipeline; the HDR10 PQ-out
# pipelines skip it (PQ code values are not gamma, and the TV owns HDR black).
#   floor: (c - b) / (1 - b), clipped at 0 - re-anchors an elevated black.
#   toe:   cubic Hermite on [0, knee], f(0)=0, f'(0)=slope, f(knee)=knee,
#          f'(knee)=1 - C1-continuous with the identity above the knee, so no
#          visible seam and no banding step.
DEEP_BLACK = """
layout(location = 1) flat in vec3 vDeep;

vec3 deep_black(vec3 c) {
    float k = vDeep.y;
    if (k <= 0.0)
        return c;
    vec3 u = max((c - vDeep.x) / (1.0 - vDeep.x), 0.0);
    vec3 t = min(u / k, vec3(1.0));
    vec3 t2 = t * t;
    vec3 t3 = t2 * t;
    vec3 f = k * ((t3 - 2.0 * t2 + t) * vDeep.z + (-2.0 * t3 + 3.0 * t2) + (t3 - t2));
    return mix(f, u, step(vec3(1.0), t));
}
"""

# BT.601 limited-range YUV -> RGB, matching the pre-migration shaders.
NV12_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV601_8@

void main() {
    float y = texture(uY, vUV).r;
    vec2 uv = texture(uUV, vUV).rg;
    out_color = vec4(clamp(yuv601(y, uv.x, uv.y), 0.0, 1.0), 1.0);
}
"""

PLANAR_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uU;
layout(set = 1, binding = 2) uniform sampler2D uV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV601_8@

void main() {
    float y = texture(uY, vUV).r;
    out_color = vec4(clamp(yuv601(y, texture(uU, vUV).r, texture(uV, vUV).r), 0.0, 1.0), 1.0);
}
"""

# P010 10-bit SDR (BT.709 limited range, standard for HD 10-bit SDR)
P010_SDR_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV709_10@

void main() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;
    out_color = vec4(clamp(yuv709(y, uv.x, uv.y), 0.0, 1.0), 1.0);
}
"""

# 10-bit paths: P010 stores 10 bits in the high bits of a 16-bit sample, so the
# R16/RG16 UNORM fetch comes back scaled by 65535/1023 = 64.0616 too small.
HDR_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV2020_10@


/*
 * HDR -> SDR, the way broadcast does it (#hdr-brightness):
 *   linear BT.2020 light in nits
 *   -> BT.2020 to BT.709 primaries (without it every HDR colour reads washed out)
 *   -> ITU-R BT.2390 EETF on max(R,G,B), in the PQ domain: shadows and mids keep
 *      their mastered level, only highlights roll off towards the target peak
 *   -> divide by the SDR target (100 nits = SDR reference white) and encode.
 * The old curve was Reinhard at 100 nits, which put reference white at 50 %
 * and dimmed everything under it too - "HDR looks dark".
 */
const float SRC_PEAK = 1000.0;   /* assumed mastering peak - the common case */
const float SDR_PEAK = 100.0;    /* the SDR display the image is fitted to */

float pq_oetf(float nits) {
    float Y = pow(clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * Y) / (1.0 + 18.6875 * Y), 78.84375);
}

float pq_to_nits(float N) {
    float Np = pow(max(N, 0.0), 1.0 / 78.84375);
    return 10000.0 * pow(max(Np - 0.8359375, 0.0) / (18.8515625 - 18.6875 * Np),
                         1.0 / 0.1593017578125);
}

/* BT.2390 EETF: source [0, SRC_PEAK] -> [0, SDR_PEAK], Hermite knee in PQ. */
float eetf(float nits) {
    float maxLum = pq_oetf(SRC_PEAK);
    float e1 = min(pq_oetf(nits) / maxLum, 1.0);
    float maxT = pq_oetf(SDR_PEAK) / maxLum;
    float ks = 1.5 * maxT - 0.5;
    float e2 = e1;
    if (e1 > ks) {
        float t = (e1 - ks) / (1.0 - ks);
        float t2 = t * t, t3 = t2 * t;
        e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
           + (t3 - 2.0 * t2 + t) * (1.0 - ks)
           + (-2.0 * t3 + 3.0 * t2) * maxT;
    }
    return pq_to_nits(e2 * maxLum);
}

vec3 hdr_nits_to_sdr(vec3 nits2020) {
    /* BT.2020 -> BT.709 primaries (linear light, ITU-R BT.2087) */
    vec3 c = vec3(dot(nits2020, vec3( 1.6605, -0.5876, -0.0728)),
                  dot(nits2020, vec3(-0.1246,  1.1329, -0.0083)),
                  dot(nits2020, vec3(-0.0182, -0.1006,  1.1187)));
    c = max(c, vec3(0.0));
    /* tone-map each channel on its own. Below the knee the EETF is the
     * identity, so mids keep their colour; above it the channels converge,
     * so highlights roll off to white. Scaling all three by the max
     * channel's factor kept a highlight's small tint at full strength:
     * bright windows and skies came out pink/cyan mottled. */
    c = vec3(eetf(c.r), eetf(c.g), eetf(c.b));
    vec3 sdr = clamp(c / SDR_PEAK, 0.0, 1.0);
    return pow(sdr, vec3(1.0 / 2.2));
}

void main() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;

    vec3 pq_rgb = clamp(yuv2020(y, uv.x, uv.y), 0.0, 1.0);
    vec3 nits = vec3(pq_to_nits(pq_rgb.r), pq_to_nits(pq_rgb.g), pq_to_nits(pq_rgb.b));
    out_color = vec4(hdr_nits_to_sdr(nits), 1.0);
}
"""

HLG_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV2020_10@

/* ARIB STD-B67 (HLG) electro-optical transfer function. */
float hlg_eotf(float e) {
    if (e <= 0.5)
        return (e * e) / 3.0;
    return (exp((e - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
}


/*
 * HDR -> SDR, the way broadcast does it (#hdr-brightness):
 *   linear BT.2020 light in nits
 *   -> BT.2020 to BT.709 primaries (without it every HDR colour reads washed out)
 *   -> ITU-R BT.2390 EETF on max(R,G,B), in the PQ domain: shadows and mids keep
 *      their mastered level, only highlights roll off towards the target peak
 *   -> divide by the SDR target (100 nits = SDR reference white) and encode.
 * The old curve was Reinhard at 100 nits, which put reference white at 50 %
 * and dimmed everything under it too - "HDR looks dark".
 */
const float SRC_PEAK = 1000.0;   /* assumed mastering peak - the common case */
const float SDR_PEAK = 100.0;    /* the SDR display the image is fitted to */

float pq_oetf(float nits) {
    float Y = pow(clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * Y) / (1.0 + 18.6875 * Y), 78.84375);
}

float pq_to_nits(float N) {
    float Np = pow(max(N, 0.0), 1.0 / 78.84375);
    return 10000.0 * pow(max(Np - 0.8359375, 0.0) / (18.8515625 - 18.6875 * Np),
                         1.0 / 0.1593017578125);
}

/* BT.2390 EETF: source [0, SRC_PEAK] -> [0, SDR_PEAK], Hermite knee in PQ. */
float eetf(float nits) {
    float maxLum = pq_oetf(SRC_PEAK);
    float e1 = min(pq_oetf(nits) / maxLum, 1.0);
    float maxT = pq_oetf(SDR_PEAK) / maxLum;
    float ks = 1.5 * maxT - 0.5;
    float e2 = e1;
    if (e1 > ks) {
        float t = (e1 - ks) / (1.0 - ks);
        float t2 = t * t, t3 = t2 * t;
        e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
           + (t3 - 2.0 * t2 + t) * (1.0 - ks)
           + (-2.0 * t3 + 3.0 * t2) * maxT;
    }
    return pq_to_nits(e2 * maxLum);
}

vec3 hdr_nits_to_sdr(vec3 nits2020) {
    /* BT.2020 -> BT.709 primaries (linear light, ITU-R BT.2087) */
    vec3 c = vec3(dot(nits2020, vec3( 1.6605, -0.5876, -0.0728)),
                  dot(nits2020, vec3(-0.1246,  1.1329, -0.0083)),
                  dot(nits2020, vec3(-0.0182, -0.1006,  1.1187)));
    c = max(c, vec3(0.0));
    /* tone-map each channel on its own. Below the knee the EETF is the
     * identity, so mids keep their colour; above it the channels converge,
     * so highlights roll off to white. Scaling all three by the max
     * channel's factor kept a highlight's small tint at full strength:
     * bright windows and skies came out pink/cyan mottled. */
    c = vec3(eetf(c.r), eetf(c.g), eetf(c.b));
    vec3 sdr = clamp(c / SDR_PEAK, 0.0, 1.0);
    return pow(sdr, vec3(1.0 / 2.2));
}

void main() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;

    vec3 hlg_rgb = clamp(yuv2020(y, uv.x, uv.y), 0.0, 1.0);
    vec3 scene = vec3(hlg_eotf(hlg_rgb.r), hlg_eotf(hlg_rgb.g), hlg_eotf(hlg_rgb.b));
    /* BT.2100 HLG OOTF for a 1000-nit display: system gamma 1.2, on luminance */
    float ys = max(dot(scene, vec3(0.2627, 0.6780, 0.0593)), 1e-6);
    vec3 nits = 1000.0 * pow(ys, 0.2) * scene;
    out_color = vec4(hdr_nits_to_sdr(nits), 1.0);
}
"""


# ---------------------------------------------------------------------------
# Real HDR10 output (the display is registered Bgr10A2Bt2100Pq): these write
# BT.2020 PQ code values straight to a 10:10:10:2 scanout. Nothing is tone
# mapped - the TV does that for its own panel, which is the point of HDR10.
# ---------------------------------------------------------------------------

PQ_OUT_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV2020_10@

/* HDR10 source -> HDR10 output: the decoded R'G'B' already IS BT.2020 PQ, so
 * the only work is YCbCr -> RGB. */
void main() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;
    out_color = vec4(clamp(yuv2020(y, uv.x, uv.y), 0.0, 1.0), 1.0);
}
"""

HLG_PQ_FS = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;

@YUV2020_10@

float hlg_eotf(float e) {
    if (e <= 0.5)
        return (e * e) / 3.0;
    return (exp((e - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
}

float pq_oetf(float nits) {
    float Y = pow(clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * Y) / (1.0 + 18.6875 * Y), 78.84375);
}

/* HLG -> HDR10: scene light, the BT.2100 OOTF for a 1000-nit reference
 * display (system gamma 1.2, on luminance), then PQ-encode. BT.2020 both
 * sides, so no primaries conversion. */
void main() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;
    vec3 hlg_rgb = clamp(yuv2020(y, uv.x, uv.y), 0.0, 1.0);
    vec3 scene = vec3(hlg_eotf(hlg_rgb.r), hlg_eotf(hlg_rgb.g), hlg_eotf(hlg_rgb.b));
    float ys = max(dot(scene, vec3(0.2627, 0.6780, 0.0593)), 1e-6);
    vec3 nits = 1000.0 * pow(ys, 0.2) * scene;
    out_color = vec4(pq_oetf(nits.r), pq_oetf(nits.g), pq_oetf(nits.b), 1.0);
}
"""

# ---------------------------------------------------------------------------
# Dolby Vision Profile 5. The picture is Dolby's reshaped IPT-PQ-c2 signal, not
# YCbCr, so it needs the frame's RPU: per-component reshaping curves on the raw
# signal, the RPU's YCC->L'M'S' matrix, PQ EOTF, then LMS->BT.2020 RGB. This is
# libplacebo's pl_shader_dovi_reshape + DOLBYVISION decode. evo_dovi.c turns the
# RPU into DoviParams; keep the two layouts in step (evo_dovi_params).
# ---------------------------------------------------------------------------

DOVI_COMMON = """
layout(set = 1, binding = 2, std140) uniform DoviParams {
    vec4 ycc[3];
    vec4 off;
    vec4 lms[3];
    vec4 lohi[3];     /* lo, hi, has curve */
    vec4 piv[6];      /* inner pivots, 2 per component, 1e9 padded */
    vec4 coef[24];    /* per piece: poly {c0,c1,c2,0} or MMR {const,idx,-,order} */
    vec4 mmr[144];    /* 48 per component */
} dv;

float dv_reshape(int c, vec3 sig) {
    vec4 lh = dv.lohi[c];
    float s = sig[c];
    if (lh.z == 0.0)
        return s;
    vec4 p0 = dv.piv[c * 2];
    vec4 p1 = dv.piv[c * 2 + 1];
    int i = int(s >= p0.x) + int(s >= p0.y) + int(s >= p0.z) + int(s >= p0.w)
          + int(s >= p1.x) + int(s >= p1.y) + int(s >= p1.z);
    vec4 co = dv.coef[c * 8 + i];
    float r;
    if (co.w == 0.0) {
        r = (co.z * s + co.y) * s + co.x;
    } else {
        int m = c * 48 + int(co.y);
        vec4 sx = vec4(sig.xxy * sig.yzz, sig.x * sig.y * sig.z);
        r = co.x + dot(dv.mmr[m].xyz, sig) + dot(dv.mmr[m + 1], sx);
        if (co.w >= 2.0) {
            vec3 s2 = sig * sig;
            vec4 x2 = sx * sx;
            r += dot(dv.mmr[m + 2].xyz, s2) + dot(dv.mmr[m + 3], x2);
            if (co.w >= 3.0)
                r += dot(dv.mmr[m + 4].xyz, s2 * sig) + dot(dv.mmr[m + 5], x2 * sx);
        }
    }
    return clamp(r, lh.x, lh.y);
}

/* PQ code value -> linear light, 1.0 = 10000 nits */
vec3 pq_eotf3(vec3 x) {
    x = pow(max(x, vec3(0.0)), vec3(1.0 / 78.84375));
    x = max(x - vec3(0.8359375), vec3(0.0)) / (vec3(18.8515625) - vec3(18.6875) * x);
    return pow(x, vec3(1.0 / 0.1593017578125));
}

/* Linear BT.2020 light in nits for this pixel. */
vec3 dovi_nits() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;
    vec3 sig = clamp(vec3(y, uv), 0.0, 1.0);
    vec3 t = vec3(dv_reshape(0, sig), dv_reshape(1, sig), dv_reshape(2, sig)) - dv.off.xyz;
    vec3 lmsp = vec3(dot(dv.ycc[0].xyz, t), dot(dv.ycc[1].xyz, t), dot(dv.ycc[2].xyz, t));
    vec3 l = pq_eotf3(lmsp);
    vec3 rgb = vec3(dot(dv.lms[0].xyz, l), dot(dv.lms[1].xyz, l), dot(dv.lms[2].xyz, l));
    return max(rgb, vec3(0.0)) * 10000.0;
}
"""

DOVI_HEAD = """#version 450

layout(set = 1, binding = 0) uniform sampler2D uY;
layout(set = 1, binding = 1) uniform sampler2D uUV;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 out_color;
"""


def _between(text: str, start: str, end: str) -> str:
    a = text.index(start)
    return text[a:text.index(end, a)]


# HDR -> SDR tail shared with HDR_FS: pq_oetf, pq_to_nits, eetf, hdr_nits_to_sdr.
_SDR_TAIL = _between(HDR_FS, "const float SRC_PEAK", "void main()")

DOVI_FS = DOVI_HEAD + DOVI_COMMON + "\n" + _SDR_TAIL + """
void main() {
    out_color = vec4(hdr_nits_to_sdr(dovi_nits()), 1.0);
}
"""

DOVI_PQ_FS = DOVI_HEAD + DOVI_COMMON + """
float pq_oetf(float nits) {
    float Y = pow(clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * Y) / (1.0 + 18.6875 * Y), 78.84375);
}


/*
 * HDR peak mapping (EVO "HDR peak" setting). BT.2390 EETF in the PQ domain on
 * max(R,G,B), applied as one gain to all three channels so hue and saturation
 * survive. `src` is the brightest the picture gets (Dolby Vision L1 max per
 * shot, else the HDR10 MaxCLL / mastering peak), `dst` the panel peak. Below
 * the knee and whenever src <= dst it is the identity.
 */
float hm_pq(float nits) {
    float Y = pow(clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * Y) / (1.0 + 18.6875 * Y), 78.84375);
}

float hm_nits(float N) {
    float Np = pow(max(N, 0.0), 1.0 / 78.84375);
    return 10000.0 * pow(max(Np - 0.8359375, 0.0) / (18.8515625 - 18.6875 * Np),
                         1.0 / 0.1593017578125);
}

vec3 hdr_peak_map(vec3 nits, float src, float dst) {
    if (dst <= 0.0 || src <= dst)
        return nits;
    float m = max(max(nits.r, nits.g), nits.b);
    if (m <= 0.0)
        return nits;
    float maxLum = hm_pq(src);
    float e1 = min(hm_pq(m) / maxLum, 1.0);
    float maxT = hm_pq(dst) / maxLum;
    float ks = 1.5 * maxT - 0.5;
    float e2 = e1;
    if (e1 > ks) {
        float t = (e1 - ks) / (1.0 - ks);
        float t2 = t * t, t3 = t2 * t;
        e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
           + (t3 - 2.0 * t2 + t) * (1.0 - ks)
           + (-2.0 * t3 + 3.0 * t2) * maxT;
    }
    return nits * (hm_nits(e2 * maxLum) / m);
}

/* -> HDR10 output: BT.2020 PQ. With the HDR peak setting on, the shot is fitted
 * to the panel from its own L1 metadata (lohi[0].w source, lohi[1].w target);
 * otherwise the TV tone-maps. */
void main() {
    vec3 n = hdr_peak_map(dovi_nits(), dv.lohi[0].w, dv.lohi[1].w);
    out_color = vec4(pq_oetf(n.r), pq_oetf(n.g), pq_oetf(n.b), 1.0);
}
"""


# HDR10 / Dolby Vision profile 7-8 base layer -> HDR10 output, fitted to the
# panel peak (the HDR peak setting). Same DoviParams buffer as the P5 pipes so
# the runtime binds it the same way; only lohi[0].w (source peak) and lohi[1].w
# (target peak) are read.
PQ_DYN_FS = DOVI_HEAD + """
layout(set = 1, binding = 2, std140) uniform DoviParams {
    vec4 ycc[3];
    vec4 off;
    vec4 lms[3];
    vec4 lohi[3];
} dv;

@YUV2020_10@
""" + """
/*
 * HDR peak mapping (EVO "HDR peak" setting). BT.2390 EETF in the PQ domain on
 * max(R,G,B), applied as one gain to all three channels so hue and saturation
 * survive. `src` is the brightest the picture gets (Dolby Vision L1 max per
 * shot, else the HDR10 MaxCLL / mastering peak), `dst` the panel peak. Below
 * the knee and whenever src <= dst it is the identity.
 */
float hm_pq(float nits) {
    float Y = pow(clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * Y) / (1.0 + 18.6875 * Y), 78.84375);
}

float hm_nits(float N) {
    float Np = pow(max(N, 0.0), 1.0 / 78.84375);
    return 10000.0 * pow(max(Np - 0.8359375, 0.0) / (18.8515625 - 18.6875 * Np),
                         1.0 / 0.1593017578125);
}

vec3 hdr_peak_map(vec3 nits, float src, float dst) {
    if (dst <= 0.0 || src <= dst)
        return nits;
    float m = max(max(nits.r, nits.g), nits.b);
    if (m <= 0.0)
        return nits;
    float maxLum = hm_pq(src);
    float e1 = min(hm_pq(m) / maxLum, 1.0);
    float maxT = hm_pq(dst) / maxLum;
    float ks = 1.5 * maxT - 0.5;
    float e2 = e1;
    if (e1 > ks) {
        float t = (e1 - ks) / (1.0 - ks);
        float t2 = t * t, t3 = t2 * t;
        e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
           + (t3 - 2.0 * t2 + t) * (1.0 - ks)
           + (-2.0 * t3 + 3.0 * t2) * maxT;
    }
    return nits * (hm_nits(e2 * maxLum) / m);
}
""" + """
void main() {
    float y = texture(uY, vUV).r * 64.0615844;
    vec2 uv = texture(uUV, vUV).rg * 64.0615844;
    vec3 pq = clamp(yuv2020(y, uv.x, uv.y), 0.0, 1.0);
    vec3 n = vec3(hm_nits(pq.r), hm_nits(pq.g), hm_nits(pq.b));
    n = hdr_peak_map(n, dv.lohi[0].w, dv.lohi[1].w);
    out_color = vec4(hm_pq(n.r), hm_pq(n.g), hm_pq(n.b), 1.0);
}
"""

DOVI_PARAMS_BYTES = (3 + 1 + 3 + 3 + 6 + 24 + 144) * 16



# Limited-range Y'CbCr -> R'G'B', exact for the bit depth. Each function takes
# the raw normalised samples (code / (2^bits - 1)) and removes the offsets
# itself: luma 16..235 (8-bit) or 64..940 (10-bit), chroma 16..240 or 64..960
# around 128 / 512. The chroma gain (255/224, 1023/896) matters: leaving it out
# - as the BT.2020 paths once did - desaturates every colour by about 12 %.
_MATRICES = {
    # Kr/Kb-derived coefficients for full-range chroma: (R<-V, G<-U, G<-V, B<-U)
    "601":  (1.402,  -0.344136, -0.714136, 1.772),
    "709":  (1.5748, -0.187324, -0.468124, 1.8556),
    "2020": (1.4746, -0.164553, -0.571353, 1.8814),
}


def yuv_fn(matrix: str, bits: int) -> str:
    if bits == 10:
        yoff, ys, coff, cs = 64.0 / 1023.0, 1023.0 / 876.0, 512.0 / 1023.0, 1023.0 / 896.0
    else:
        yoff, ys, coff, cs = 16.0 / 255.0, 255.0 / 219.0, 128.0 / 255.0, 255.0 / 224.0
    rv, gu, gv, bu = _MATRICES[matrix]
    return f"""vec3 yuv{matrix}(float y, float u, float v) {{
    float Yp = (y - {yoff:.9f}) * {ys:.9f};
    float U = (u - {coff:.9f}) * {cs:.9f};
    float V = (v - {coff:.9f}) * {cs:.9f};
    return vec3(Yp + {rv:.6f} * V,
                Yp + ({gu:.6f}) * U + ({gv:.6f}) * V,
                Yp + {bu:.6f} * U);
}}"""


def resolve_yuv(fs: str) -> str:
    for m in _MATRICES:
        for b in (8, 10):
            fs = fs.replace(f"@YUV{m}_{b}@", yuv_fn(m, b))
    assert "@YUV" not in fs, "unresolved yuv placeholder"
    return fs


def resource_mapping(sampler_count: int, dovi: bool = False) -> str:
    """Vertex uniform block at set 0, fragment samplers at set 1.

    visibility 2 = vertex stage, 64 = fragment stage. The vertex stage has no
    IndirectUserDataVaPtr because it takes no vertex buffer.

    `dovi` adds the DoviParams buffer to the END of the fragment texture table
    (set 1 binding 2, V# at dword sampler_count*12), so it needs no user SGPR
    of its own and the table is still classified as the texture table.
    """
    lines = [
        "userDataNode[0].visibility = 2",
        "userDataNode[0].type = DescriptorTableVaPtr",
        "userDataNode[0].offsetInDwords = 0",
        "userDataNode[0].sizeInDwords = 1",
        "userDataNode[0].next[0].type = DescriptorConstBuffer",
        "userDataNode[0].next[0].offsetInDwords = 0",
        "userDataNode[0].next[0].sizeInDwords = 4",
        "userDataNode[0].next[0].set = 0",
        "userDataNode[0].next[0].binding = 0",
        "userDataNode[1].visibility = 64",
        "userDataNode[1].type = DescriptorTableVaPtr",
        "userDataNode[1].offsetInDwords = 0",
        "userDataNode[1].sizeInDwords = 1",
    ]
    for i in range(sampler_count):
        lines += [
            f"userDataNode[1].next[{i}].type = DescriptorCombinedTexture",
            f"userDataNode[1].next[{i}].offsetInDwords = {i * 12}",
            f"userDataNode[1].next[{i}].sizeInDwords = 12",
            f"userDataNode[1].next[{i}].set = 1",
            f"userDataNode[1].next[{i}].binding = {i}",
        ]
    if dovi:
        i = sampler_count
        lines += [
            f"userDataNode[1].next[{i}].type = DescriptorConstBuffer",
            f"userDataNode[1].next[{i}].offsetInDwords = {i * 12}",
            f"userDataNode[1].next[{i}].sizeInDwords = 4",
            f"userDataNode[1].next[{i}].set = 1",
            f"userDataNode[1].next[{i}].binding = {i}",
        ]
    return "\n".join(lines)


# Debanding (experimental, Settings -> Experimental -> DEBANDING). Low-bitrate
# streams quantise smooth gradients - skies, fog, dark walls, anime fills -
# into flat steps the codec then keeps. Each plane lookup is replaced by a
# flash3kyuu-style filter: four taps on a cross at a random distance and angle
# around the pixel, averaged; where the pixel differs from that average by
# less than a threshold it is part of a band and takes the average, where it
# differs more it is a real edge or texture and is kept. A second, wider and
# stricter pass runs at High. The strength rides in the vertex constants'
# spare slot as a flat varying, so Off costs one branch and nothing else.
#   Low:  threshold 0.0029 of full scale, radius 16 px, one pass
#   High: threshold 0.0047, radius 24 px, two passes
# The threshold is in units of the decoded signal, so the 10-bit pipelines
# (whose P010 texels read 1/64.06 of it) pass that scale as `unit`.
DEBAND = """
layout(location = 3) flat in float vDeband;

float evo_db_rand(inout uint h) {
    h ^= h >> 16; h *= 0x7feb352du;
    h ^= h >> 15; h *= 0x846ca68bu;
    h ^= h >> 16;
    return float(h & 0xffffu) * (1.0 / 65536.0);
}

vec4 evo_deband(sampler2D t, vec2 uv, float unit) {
    vec4 c = texture(t, uv);
    if (vDeband < 0.5)
        return c;
    vec3 p = vDeband < 1.5 ? vec3(0.0029, 16.0, 1.0) : vec3(0.0047, 24.0, 2.0);
    vec2 px = 1.0 / vec2(textureSize(t, 0));
    uvec2 q = uvec2(gl_FragCoord.xy);
    uint h = (q.x * 0x9e3779b9u) ^ (q.y * 0x85ebca6bu) ^ 0x27d4eb2fu;
    for (int i = 1; i <= 2; ++i) {
        if (float(i) > p.z)
            break;
        float r = p.y * float(i) * evo_db_rand(h);
        float a = 6.2831853 * evo_db_rand(h);
        vec2 d = r * vec2(cos(a), sin(a));
        vec2 o1 = d * px;
        vec2 o2 = vec2(-d.y, d.x) * px;
        vec4 avg = 0.25 * (texture(t, uv + o1) + texture(t, uv - o1) +
                           texture(t, uv + o2) + texture(t, uv - o2));
        float thr = p.x * unit / float(i);
        c = mix(avg, c, step(vec4(thr), abs(c - avg)));
    }
    return c;
}
"""

_PLANE_LOOKUP = re.compile(r"texture\((uY|uUV|uU|uV), vUV\)")


def with_deband(fs: str) -> str:
    """Route every plane lookup through evo_deband()."""
    decl = "layout(location = 0) out vec4 out_color;\n"
    assert fs.count(decl) == 1, "unexpected fragment layout"
    unit = "(1.0 / 64.0615844)" if "64.0615844" in fs else "1.0"
    fs, n = _PLANE_LOOKUP.subn(lambda m: f"evo_deband({m.group(1)}, vUV, {unit})", fs)
    assert n > 0, "no plane lookup to deband"
    return fs.replace(decl, decl + DEBAND)


def with_deep_black(fs: str) -> str:
    """Rename the stage's main() to shade() and wrap it with the toe curve."""
    decl = "layout(location = 0) out vec4 out_color;\n"
    assert decl in fs and fs.count("void main() {") == 1, "unexpected fragment layout"
    fs = fs.replace(decl, decl + DEEP_BLACK)
    fs = fs.replace("void main() {", "void shade() {")
    return fs + """
void main() {
    shade();
    out_color = vec4(deep_black(out_color.rgb), 1.0);
}
"""


def build(name: str, fs: str, samplers: int, comment: str, dovi: bool = False) -> None:
    fs = with_deband(resolve_yuv(fs))
    if "pq_out" not in name and "pq_dyn" not in name:
        fs = with_deep_black(fs)
    text = f"""; {name} - {comment}
; Generated by tools/gen_video_pipes.py. Edit the generator, not this file.
;
; Fullscreen quad built from gl_VertexIndex, so there is no vertex buffer and no
; [VertexInputState]. Fragment samplers live at set 1 because the vertex stage
; already owns set 0 binding 0 for its uniform block.

[Version]
version = 65

[VsGlsl]
{VS}
[VsInfo]
entryPoint = main

[FsGlsl]
{fs}
[FsInfo]
entryPoint = main

[ResourceMapping]
{resource_mapping(samplers, dovi)}

[GraphicsPipelineState]
topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
nggState.enableNgg = 1
nggState.enableGsUse = 0
; R8G8B8A8 because the shader exports plain RGBA; the BGRA ordering the scanout
; wants is done by COMP_SWAP=ALT in CB_COLOR0_INFO (see evo_agc_runtime.c).
colorBuffer[0].format = VK_FORMAT_R8G8B8A8_UNORM
colorBuffer[0].channelWriteMask = 15
colorBuffer[0].blendEnable = 0
"""
    path = SHADER_DIR / f"{name}.pipe"
    path.write_text(text, encoding="utf-8", newline="\n")
    print(f"  wrote {path.name} ({samplers} sampler(s))")


def main() -> int:
    print("Generating video .pipe files...")
    build("video_yuv_nv12", NV12_FS, 2, "NV12 8-bit SDR, BT.601 limited range")
    build("video_yuv_planar", PLANAR_FS, 3, "planar I420 8-bit SDR, BT.601 limited")
    # HD and UHD SDR is BT.709; BT.601 is only right for SD. The runtime picks
    # by picture height (the usual rule when a stream is untagged).
    build("video_yuv_nv12_709", NV12_FS.replace("@YUV601_8@", "@YUV709_8@").replace("yuv601(", "yuv709("),
          2, "NV12 8-bit SDR, BT.709 limited range")
    build("video_yuv_planar_709", PLANAR_FS.replace("@YUV601_8@", "@YUV709_8@").replace("yuv601(", "yuv709("),
          3, "planar I420 8-bit SDR, BT.709 limited")
    build("video_yuv_p010_sdr", P010_SDR_FS, 2, "P010 10-bit SDR, BT.709 limited range")
    build("video_yuv_p010_hdr", HDR_FS, 2, "P010 10-bit PQ (ST.2084) -> SDR: BT.2390 EETF + BT.2020->709")
    build("video_yuv_p010_hlg", HLG_FS, 2, "P010 10-bit HLG (ARIB STD-B67) -> SDR: BT.2100 OOTF + BT.2390 EETF + BT.2020->709")
    build("video_yuv_p010_pq_out", PQ_OUT_FS, 2, "P010 HDR10 -> HDR10 output (PQ passthrough)")
    build("video_yuv_p010_hlg_pq_out", HLG_PQ_FS, 2, "P010 HLG -> HDR10 output (BT.2100 OOTF, PQ)")
    build("video_yuv_p010_dovi", DOVI_FS, 2, "P010 Dolby Vision P5 -> SDR (RPU reshape + BT.2390 EETF)", dovi=True)
    build("video_yuv_p010_dovi_pq_out", DOVI_PQ_FS, 2, "P010 Dolby Vision P5 -> HDR10 output (RPU reshape, PQ, optional peak mapping)", dovi=True)
    build("video_yuv_p010_pq_dyn", PQ_DYN_FS, 2, "P010 HDR10 / DV base layer -> HDR10 output, fitted to the panel peak", dovi=True)

    # 8-bit HDR: HEVC Main (8-bit) carrying HLG / PQ over BT.2020 exists -
    # broadcast 4K HLG channels do it. Same maths; the NV12 planes are R8/RG8
    # and already sample as 0..1, so drop the 10-bit-in-16 rescale.
    def eight_bit(fs):
        out = fs.replace(" * 64.0615844", "").replace("@YUV2020_10@", "@YUV2020_8@")
        assert "64.0615844" not in out
        return out

    build("video_yuv_nv12_hdr", eight_bit(HDR_FS), 2, "NV12 8-bit PQ -> SDR (BT.2390 EETF + BT.2020->709)")
    build("video_yuv_nv12_hlg", eight_bit(HLG_FS), 2, "NV12 8-bit HLG -> SDR (BT.2100 OOTF + BT.2390 EETF + BT.2020->709)")
    build("video_yuv_nv12_pq_out", eight_bit(PQ_OUT_FS), 2, "NV12 8-bit PQ -> HDR10 output (PQ passthrough)")
    build("video_yuv_nv12_hlg_pq_out", eight_bit(HLG_PQ_FS), 2, "NV12 8-bit HLG -> HDR10 output (BT.2100 OOTF, PQ)")
    print("OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
