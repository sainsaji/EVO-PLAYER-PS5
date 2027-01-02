/*
 * evo_provider_bundle.c - a provider's cache directory (see the header), and
 * the SHA-256 the plugin Marketplace checks zips with.
 *
 * PATH SAFETY. evo_bundle_path() is the only way to turn a name into a real
 * path under a provider's directory, and it refuses anything that could leave
 * it: an artwork file named "../../../data/evoplayer/emby.conf" would
 * otherwise be written over stored credentials.
 *
 * SHA-256 is implemented here rather than called out to OpenSSL so that the
 * check behaves identically in the -DNO_OPENSSL=1 test build and the shipping
 * one. A verification step that silently becomes a no-op in one build is
 * worse than no verification step, because it is trusted.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "evo_provider_bundle.h"
#include "evo_data_path.h"

/* ------------------------------------------------------------------------- */
/* SHA-256 (FIPS 180-4)                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   buf_len;
} sha256_t;

static const uint32_t K256[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,
    0x923f82a4u,0xab1c5ed5u,0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,
    0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,0xe49b69c1u,0xefbe4786u,
    0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,
    0x06ca6351u,0x14292967u,0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,
    0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,0xa2bfe8a1u,0xa81a664bu,
    0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,
    0x5b9cca4fu,0x682e6ff3u,0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,
    0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_t *s, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(sha256_t *s)
{
    s->h[0] = 0x6a09e667u; s->h[1] = 0xbb67ae85u;
    s->h[2] = 0x3c6ef372u; s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu; s->h[5] = 0x9b05688cu;
    s->h[6] = 0x1f83d9abu; s->h[7] = 0x5be0cd19u;
    s->len = 0;
    s->buf_len = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    s->len += n;
    while (n > 0) {
        size_t take = 64 - s->buf_len;
        if (take > n) take = n;
        memcpy(s->buf + s->buf_len, p, take);
        s->buf_len += take;
        p += take;
        n -= take;
        if (s->buf_len == 64) {
            sha256_block(s, s->buf);
            s->buf_len = 0;
        }
    }
}

/* Lowercase hex, 64 characters plus a NUL. */
static void sha256_hex(sha256_t *s, char out[65])
{
    static const char HEX[] = "0123456789abcdef";
    uint64_t bits = s->len * 8;

    uint8_t pad = 0x80;
    sha256_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->buf_len != 56) sha256_update(s, &zero, 1);

    uint8_t be[8];
    for (int i = 0; i < 8; ++i) be[i] = (uint8_t)(bits >> (56 - i * 8));
    /* Bypass sha256_update's length accounting for the length field itself. */
    memcpy(s->buf + 56, be, 8);
    sha256_block(s, s->buf);

    for (int i = 0; i < 8; ++i) {
        for (int b = 0; b < 4; ++b) {
            uint8_t byte = (uint8_t)(s->h[i] >> (24 - b * 8));
            out[i * 8 + b * 2]     = HEX[byte >> 4];
            out[i * 8 + b * 2 + 1] = HEX[byte & 0xF];
        }
    }
    out[64] = '\0';
}

static void sha256_buf(const void *data, size_t n, char out[65])
{
    sha256_t s;
    sha256_init(&s);
    sha256_update(&s, data, n);
    sha256_hex(&s, out);
}

/* The plugin Marketplace (#400) checks zips with the same code. */
void evo_market_sha256(const void *data, size_t n, char out[65])
{
    sha256_buf(data, n, out);
}

/* ------------------------------------------------------------------------- */
/* Paths                                                                     */
/* ------------------------------------------------------------------------- */

int evo_bundle_path_safe(const char *rel)
{
    if (!rel || !*rel) return 0;

    size_t n = strlen(rel);
    if (n >= EVO_BUNDLE_MAX_PATH) return 0;

    /* Absolute, or a Windows drive letter (the host harness runs these too). */
    if (rel[0] == '/') return 0;
    if (n >= 2 && rel[1] == ':') return 0;

    /*
     * Any "scheme:" prefix: "file://..." would reach the filesystem root.
     * Rejecting every colon costs nothing - no legitimate file name needs one.
     */
    if (strchr(rel, ':')) return 0;

    /* Backslashes, so a path cannot be re-read as a Windows separator by the
     * host build after passing a forward-slash-only check here. */
    if (strchr(rel, '\\')) return 0;

    /* Control characters and anything non-ASCII: an asset name is ASCII. */
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)rel[i];
        if (c < 0x20 || c >= 0x7F) return 0;
    }

    /* Walk the components. An empty one ("a//b") and a dotted one (".", "..",
     * and also "..." which some filesystems normalise) are all refused - the
     * check is "every component has a non-dot character", which cannot be
     * fooled by a longer run of dots. */
    const char *p = rel;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0) return 0;
        int all_dots = 1;
        for (size_t i = 0; i < len; ++i)
            if (p[i] != '.') { all_dots = 0; break; }
        if (all_dots) return 0;
        if (!slash) break;
        p = slash + 1;
    }
    return 1;
}

const char *evo_bundle_dir(const char *provider_id)
{
    static _Thread_local char buf[512];
    if (!evo_provider_id_valid(provider_id)) return NULL;
    snprintf(buf, sizeof buf, "%s/providers/%s", evo_data_dir(), provider_id);
    return buf;
}

int evo_bundle_path(const char *provider_id, const char *rel,
                    char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    if (!evo_bundle_path_safe(rel)) return -1;
    const char *dir = evo_bundle_dir(provider_id);
    if (!dir) return -1;
    int n = snprintf(out, out_sz, "%s/%s", dir, rel);
    if (n < 0 || (size_t)n >= out_sz) return -1;
    return 0;
}

/* mkdir -p over the directory part of `path`, inside the bundle dir only. */
int evo_bundle_ensure_parent_dirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    char *last = strrchr(tmp, '/');
    if (!last) return 0;
    *last = '\0';

    /* Walk forward creating each level. The leading components are the data
     * root and "providers", which may not exist yet either. */
    for (char *p = tmp + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        evo_mkdir(tmp);
        *p = '/';
    }
    evo_mkdir(tmp);

    struct stat st;
    return (stat(tmp, &st) == 0) ? 0 : -1;
}
