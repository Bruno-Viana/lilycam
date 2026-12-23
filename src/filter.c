#include "filter.h"
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <math.h>
#include <string.h>

/*            name      jp            sat   mix (r row / g row / b row)                      exp    con     black point          white point        midtone tint          thr  bloom tint        bs    grain ca  vt   vs */
#ifdef LOOKS_TABLE /* host preview of candidate looks */
#include LOOKS_TABLE
#else
const Look LOOKS[LOOK_COUNT] = {
    /* All looks are tuned against the raw Vita sensor: it has a cool/cyan cast,
     * clips highlights early and is noisy, so exposure pushes are gentle, bloom
     * thresholds are high and grain is light. */
    /* hikari: cancels the cyan cast, turns hard clipped whites into warm cream with
     * peach halation (blowouts read as light), lifts blacks to hide noise. Default. */
    {"hikari", "光",         1.08f, {1.08f,0.02f,-0.04f, 0.00f,1.02f,-0.02f, -0.02f,0.04f,0.90f}, 1.00f, 0.12f, {.06f,.07f,.09f}, {1.00f,.97f,.90f}, { .02f, .00f,-.02f}, 175, {1.00f,0.88f,.72f}, .85f,  3, 1,   0, .12f},
    /* yuki: blue-white, slate-blue lifted shadows, cool white glow. Exposure sits
     * below neutral and the white point is capped under pure white so skies stay
     * blue-white instead of blowing out (the sensor already overexposes). */
    {"yuki",   "雪",         0.62f, {0.92f,0.04f,0.04f, 0.02f,0.96f,0.02f, 0.00f,0.04f,1.04f}, 0.94f, -0.10f, {.09f,.12f,.19f}, {.90f,.94f,.99f}, {-.03f, .00f, .04f}, 185, {0.88f,0.94f,1.0f}, .65f,  3, 1, 255, .10f},
    /* yoru: night shots. Teal-black shadows swallow sensor noise, streetlights glow sodium-orange */
    {"yoru",   "夜",         0.90f, {1.00f,0.00f,0.00f, 0.00f,1.00f,0.00f, 0.00f,0.05f,0.95f}, 1.00f,  0.30f, {.02f,.06f,.07f}, {1.00f,.93f,.80f}, {-.02f, .02f, .00f}, 160, {1.00f,0.75f,.45f}, 1.0f,  4, 1,   0, .25f},
    /* hatsukoi: selfies/portraits. Peach-rose skin, lavender lifted shadows, low contrast */
    {"hatsukoi","初恋",      0.85f, {1.06f,0.02f,-0.02f, 0.00f,1.00f,0.00f, 0.00f,0.00f,0.95f}, 1.05f, -0.20f, {.14f,.10f,.16f}, {1.00f,.95f,.95f}, { .03f,-.01f, .01f}, 160, {1.00f,0.85f,.88f}, .90f,  4, 1, 255, .20f},
    /* kioku: 2000s disposable-camera print. Warm brown matte blacks, yellowed whites, grain */
    {"kioku",  "記憶",       0.80f, {1.05f,0.05f,0.00f, 0.00f,1.00f,0.00f, 0.00f,0.00f,0.85f}, 1.05f,  0.10f, {.13f,.10f,.08f}, {.98f,.95f,.84f}, { .02f, .01f,-.03f}, 190, {1.00f,0.90f,.75f}, .60f,  9, 1,   0, .25f},
    /* mizu: pools, sky, water. Clean saturated aqua, Y2K summer brightness */
    {"mizu",   "水",         1.20f, {0.92f,0.04f,0.04f, 0.00f,1.02f,0.00f, 0.00f,0.06f,1.02f}, 1.03f,  0.15f, {.00f,.06f,.10f}, {.95f,1.00f,1.00f}, {-.03f, .02f, .03f}, 185, {0.85f,1.00f,1.0f}, .80f,  4, 1, 255, .12f},
    /* umi: mizu's deeper sibling. Same saturated aqua, darker exposure, white point
     * capped below white, edges fall off darker instead of hazing to white */
    {"umi",    "海",         1.20f, {0.92f,0.04f,0.04f, 0.00f,1.02f,0.00f, 0.00f,0.06f,1.02f}, 0.93f,  0.18f, {.00f,.05f,.09f}, {.88f,.95f,.97f}, {-.03f, .02f, .03f}, 200, {0.85f,1.00f,1.0f}, .60f,  4, 1,   0, .15f},
    /* ao: 2000s PS2-ad blue. Warm lift pulls skin up to its red level so it goes
     * porcelain-white, everything else is graded azure with navy blacks and a
     * blue-white glow; edges haze out to white like an old magazine scan. */
    {"ao",     "青",         1.20f, {0.90f,0.06f,0.04f, 0.02f,0.98f,0.02f, 0.00f,0.06f,1.10f}, 1.18f,  0.36f, {.00f,.03f,.17f}, {.94f,.98f,1.00f}, {-.15f,-.02f, .13f}, 168, {0.76f,0.89f,1.0f}, .95f,  5, 2, 255, .15f, 1.0f},
};
#endif

#define BW (FW / 8)
#define BH (FH / 8)

static uint8_t lut[3][256];
static int mat[9];
static int8_t base_noise[256 * 256], noise[256 * 256];
static uint8_t vigbase[FW * FH], vig[FW * FH];
static uint8_t bloom[BW * BH];
static uint8_t x0t[FW], wxt[FW];
static int bt256[3], g_ca, g_vt, g_thr, g_warm;
static int twarm[LOOK_COUNT];
/* every look's colour matrix + tone LUT, for the live thumbnails */
static int tmat[LOOK_COUNT][9];
static uint8_t tlut[LOOK_COUNT][3][256];
static void build_tables(int i, int *m9, uint8_t (*l)[256]);
static void knots_build(void);
static int nox, noy;
static uint32_t rng = 2463534242u;

static uint32_t xs(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* warm lift: the warmer the pixel (r - b), the more g and b are pulled up to r.
 * Fully on from r - b = 64 (skin); near-neutrals barely move; blues are untouched. */
static inline void warm_lift(int wk, int r, int *g, int *b) {
    int d = r - *b;
    if (d <= 0) return;
    int t = d >= 64 ? wk : (d * wk) >> 6;
    *g += ((r - *g) * t) >> 8;
    *b += ((r - *b) * t) >> 8;
}

void filter_init(void) {
    for (int i = 0; i < 256 * 256; i++) base_noise[i] = (int8_t)((int)(xs() & 255) - 128);
    for (int y = 0; y < FH; y++)
        for (int x = 0; x < FW; x++) {
            float dx = (x - FW / 2) / (float)(FW / 2), dy = (y - FH / 2) / (float)(FH / 2);
            float v = (dx * dx + dy * dy) / 2.f * 255.f;
            vigbase[y * FW + x] = v > 255.f ? 255 : (uint8_t)v;
        }
    /* bilinear lookup for bloom upsample: (x+.5)/8-.5 in 1/16 units = 2x-7 */
    for (int x = 0; x < FW; x++) {
        int f = 2 * x - 7; if (f < 0) f = 0;
        int x0 = f >> 4, w = f & 15;
        if (x0 >= BW - 1) { x0 = BW - 2; w = 15; }
        x0t[x] = (uint8_t)x0; wxt[x] = (uint8_t)w;
    }
    for (int i = 0; i < LOOK_COUNT; i++) { build_tables(i, tmat[i], tlut[i]); twarm[i] = (int)lroundf(LOOKS[i].warm * 256.f); }
    filter_set_look(0);
}

/* colour matrix (saturation x channel mix) and per-channel tone LUT for one look */
static void build_tables(int i, int *m9, uint8_t (*l)[256]) {
    const Look *L = &LOOKS[i];
    const float lw[3] = {.299f, .587f, .114f};
    float S[9];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) S[r * 3 + c] = (1.f - L->sat) * lw[c] + (r == c ? L->sat : 0.f);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            float m = 0;
            for (int k = 0; k < 3; k++) m += S[r * 3 + k] * L->mix[k * 3 + c];
            m9[r * 3 + c] = (int)lroundf(m * 256.f);
        }
    for (int c = 0; c < 3; c++)
        for (int v = 0; v < 256; v++) {
            float y = v / 255.f * L->exp; if (y > 1.f) y = 1.f;
            y = y + L->con * (y * y * (3.f - 2.f * y) - y);
            float o = L->sh[c] + (L->hi[c] - L->sh[c]) * y + L->mid[c] * 4.f * y * (1.f - y);
            l[c][v] = (uint8_t)clamp8((int)lroundf(o * 255.f));
        }
}

void filter_set_look(int i) {
    const Look *L = &LOOKS[i];
    memcpy(mat, tmat[i], sizeof mat);
    memcpy(lut, tlut[i], sizeof lut);
    knots_build();
    for (int c = 0; c < 3; c++) bt256[c] = (int)lroundf(L->bt[c] * L->bs * 256.f);
    for (int k = 0; k < 256 * 256; k++) noise[k] = (int8_t)(base_noise[k] * L->grain / 128);
    for (int k = 0; k < FW * FH; k++) vig[k] = (uint8_t)(vigbase[k] * L->vs);
    g_ca = L->ca; g_vt = L->vt; g_thr = L->thr; g_warm = twarm[i];
}

void filter_thumb(int i, const uint32_t *src, int sstride, int sw, int sh,
                  uint32_t *dst, int dstride, int w, int h) {
    const int *m = i >= 0 ? tmat[i] : NULL;
    for (int y = 0; y < h; y++) {
        const uint32_t *row = src + ((y * sh + sh / 2) / h) * sstride;
        uint32_t *o = dst + y * dstride;
        for (int x = 0; x < w; x++) {
            uint32_t p = row[(x * sw + sw / 2) / w];
            if (!m) { o[x] = p | 0xFF000000u; continue; }
            int r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255;
            if (twarm[i]) warm_lift(twarm[i], r, &g, &b);
            int R = tlut[i][0][clamp8((m[0] * r + m[1] * g + m[2] * b) >> 8)];
            int G = tlut[i][1][clamp8((m[3] * r + m[4] * g + m[5] * b) >> 8)];
            int B = tlut[i][2][clamp8((m[6] * r + m[7] * g + m[8] * b) >> 8)];
            o[x] = 0xFF000000u | (uint32_t)B << 16 | (uint32_t)G << 8 | (uint32_t)R;
        }
    }
}

/* average brightness of every 8x8 cell, from every other pixel both ways */
static int cells[BW * BH];
void filter_luma(const uint32_t *src, int stride, int by0, int by1) {
    int *out = cells;
#ifdef __ARM_NEON
    const uint8x8_t cr = vdup_n_u8(77), cg = vdup_n_u8(150), cb = vdup_n_u8(29);
    const uint8x8_t even = vreinterpret_u8_u16(vdup_n_u16(0x00FF));
    for (int by = by0; by < by1; by++) {
        uint16_t sum[BW] = {0};
        for (int yy = 0; yy < 8; yy += 2) {
            const uint8_t *row = (const uint8_t *)(src + (by * 8 + yy) * stride);
            for (int bx = 0; bx < BW; bx++) {
                __builtin_prefetch(row + bx * 32 + 256);
                uint8x8x4_t p = vld4_u8(row + bx * 32);
                uint8x8_t l = vshrn_n_u16(vmlal_u8(vmlal_u8(vmull_u8(p.val[0], cr), p.val[1], cg), p.val[2], cb), 8);
                uint32x2_t q = vpaddl_u16(vreinterpret_u16_u8(vand_u8(l, even)));
                sum[bx] += (uint16_t)(vget_lane_u32(q, 0) + vget_lane_u32(q, 1));
            }
        }
        for (int bx = 0; bx < BW; bx++) out[by * BW + bx] = sum[bx] >> 4;
    }
#else
    for (int by = by0; by < by1; by++)
        for (int bx = 0; bx < BW; bx++) {
            int sum = 0;
            for (int yy = 0; yy < 8; yy += 2) {
                const uint32_t *row = src + (by * 8 + yy) * stride + bx * 8;
                for (int xx = 0; xx < 8; xx += 2) {
                    uint32_t p = row[xx];
                    sum += (77 * (p & 255) + 150 * ((p >> 8) & 255) + 29 * ((p >> 16) & 255)) >> 8;
                }
            }
            out[by * BW + bx] = sum >> 4;
        }
#endif
}

void filter_prepare(const uint32_t *src, int stride) {
    filter_luma(src, stride, 0, BH);
    filter_glow();
}

void filter_glow(void) {
    int a[BW * BH], t[BW * BH];
    for (int k = 0; k < BW * BH; k++) a[k] = cells[k] > g_thr ? (cells[k] - g_thr) * 255 / (255 - g_thr) : 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < BH; y++)
            for (int x = 0; x < BW; x++) {
                int s = 0;
                for (int k = -2; k <= 2; k++) { int xx = x + k; xx = xx < 0 ? 0 : xx >= BW ? BW - 1 : xx; s += a[y * BW + xx]; }
                t[y * BW + x] = s / 5;
            }
        for (int y = 0; y < BH; y++)
            for (int x = 0; x < BW; x++) {
                int s = 0;
                for (int k = -2; k <= 2; k++) { int yy = y + k; yy = yy < 0 ? 0 : yy >= BH ? BH - 1 : yy; s += t[yy * BW + x]; }
                a[y * BW + x] = s / 5;
            }
    }
    for (int k = 0; k < BW * BH; k++) bloom[k] = (uint8_t)a[k];
    nox = xs() & 255; noy = xs() & 255;
}

#ifdef __ARM_NEON
/* Same picture as the plain version below, 8 pixels at a time. Each row goes through in
 * three passes over small per-channel lines that stay in the L1 cache: colours, tone +
 * glow + grain + edges, and interleave. The tone curves are read at 33 points with
 * straight lines between them, which lands within a level or two of the full table. */
static uint8_t knots[3][40];

static void knots_build(void) {
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < 32; i++) knots[c][i] = lut[c][i * 8];
        knots[c][32] = lut[c][255];
    }
}

/* tone curve, glow (screen), grain, edge haze for 8 pixels */
static inline uint8x8_t tone8(uint8x8_t p, uint8x8_t bl, int8x8_t n, uint8x8_t v, uint8x8x4_t lo, uint8x8x4_t hi, int bt, int16x8_t edge) {
    uint8x8_t i = vshr_n_u8(p, 3), f = vand_u8(p, vdup_n_u8(7));
    uint8x8_t y = vrshrn_n_u16(vmlal_u8(vmull_u8(vtbl4_u8(lo, i), vsub_u8(vdup_n_u8(8), f)), vtbl4_u8(hi, i), f), 3);
    uint8x8_t b = vshrn_n_u16(vmulq_n_u16(vmovl_u8(bl), (uint16_t)bt), 8);
    y = vadd_u8(y, vshrn_n_u16(vmull_u8(vmvn_u8(y), b), 8));
    int16x8_t s = vaddw_s8(vreinterpretq_s16_u16(vmovl_u8(y)), n);
    int16x8_t w = vreinterpretq_s16_u16(vmovl_u8(v));
    return vqmovun_s16(vaddq_s16(s, vshrq_n_s16(vmulq_s16(vsubq_s16(edge, s), w), 8)));
}

/* One channel of one row. Two groups per round: the steps depend on each other and the CPU
 * can't reorder NEON work itself, so a second group fills the waits of the first. */
static void channel_row(const uint8_t *in, uint8_t *out, const uint8_t *k, const uint8_t *bl, int bt, const int8_t *n, const uint8_t *v, int vt) {
    uint8x8x4_t lo = {{vld1_u8(k), vld1_u8(k + 8), vld1_u8(k + 16), vld1_u8(k + 24)}};
    uint8x8x4_t hi = {{vld1_u8(k + 1), vld1_u8(k + 9), vld1_u8(k + 17), vld1_u8(k + 25)}};
    const int16x8_t edge = vdupq_n_s16((int16_t)vt);
    for (int x = 0; x < FW; x += 16) {
        uint8x8_t a = tone8(vld1_u8(in + x), vld1_u8(bl + x), vld1_s8(n + x), vld1_u8(v + x), lo, hi, bt, edge);
        uint8x8_t b = tone8(vld1_u8(in + x + 8), vld1_u8(bl + x + 8), vld1_s8(n + x + 8), vld1_u8(v + x + 8), lo, hi, bt, edge);
        vst1_u8(out + x, a);
        vst1_u8(out + x + 8, b);
    }
}

static inline uint8x8_t mix3(int16x8_t r, int16x8_t g, int16x8_t b, const int *m) {
    int32x4_t l = vmull_n_s16(vget_low_s16(r), (int16_t)m[0]), h = vmull_n_s16(vget_high_s16(r), (int16_t)m[0]);
    l = vmlal_n_s16(l, vget_low_s16(g), (int16_t)m[1]); h = vmlal_n_s16(h, vget_high_s16(g), (int16_t)m[1]);
    l = vmlal_n_s16(l, vget_low_s16(b), (int16_t)m[2]); h = vmlal_n_s16(h, vget_high_s16(b), (int16_t)m[2]);
    return vqmovun_s16(vcombine_s16(vshrn_n_s32(l, 8), vshrn_n_s32(h, 8)));
}

void filter_rows(const uint32_t *src, int sstride, uint32_t *dst, int dstride, int y0, int y1) {
    static const uint8_t up[8] = {1, 3, 5, 7, 9, 11, 13, 15}, down[8] = {15, 13, 11, 9, 7, 5, 3, 1};
    const uint8x8_t wu = vld1_u8(up), wd = vld1_u8(down), alpha = vdup_n_u8(255), lim = vdup_n_u8(64);
    const int ca = g_ca, wk = g_warm;
    uint8_t ch[3][FW], fin[3][FW], glow[FW], col[BW];
    int8_t grain[FW + 256];
    for (int y = y0; y < y1; y++) {
        const uint32_t *row = src + y * sstride;
        uint32_t *o = dst + y * dstride;

        /* glow, scaled up from the 80x45 map; pixels 4.. of a cell blend towards the next */
        int f = 2 * y - 7; if (f < 0) f = 0;
        int yb = f >> 4, wy = f & 15;
        if (yb >= BH - 1) { yb = BH - 2; wy = 15; }
        const uint8_t *r0 = bloom + yb * BW, *r1 = r0 + BW;
        for (int bx = 0; bx < BW; bx++) col[bx] = (uint8_t)((r0[bx] * (16 - wy) + r1[bx] * wy) >> 4);
        memset(glow, col[0], 4);
        for (int k = 0; k < BW - 1; k++)
            vst1_u8(glow + 4 + k * 8, vshrn_n_u16(vmlal_u8(vmull_u8(vdup_n_u8(col[k]), wd), vdup_n_u8(col[k + 1]), wu), 4));
        memset(glow + FW - 4, (col[BW - 2] + col[BW - 1] * 15) >> 4, 4);

        /* the 256-wide noise row, repeated along the line from a random start */
        const int8_t *nrow = noise + ((y + noy) & 255) * 256;
        memcpy(grain, nrow + nox, 256 - nox);
        for (int k = 256 - nox; k < FW; k += 256) memcpy(grain + k, nrow, 256);

        /* chroma shift (red from the right, blue from the left), warm lift, colour matrix */
        for (int x = 0; x < FW; x += 8) {
            uint32_t tr[8], tb[8];
            __builtin_prefetch(row + x + 64); /* the frame comes straight from DMA: nothing is cached yet */
            const uint32_t *pr = row + x + ca, *pb = row + x - ca;
            if (x + 8 + ca > FW) { for (int k = 0; k < 8; k++) tr[k] = row[x + k + ca < FW ? x + k + ca : FW - 1]; pr = tr; }
            if (x < ca) { for (int k = 0; k < 8; k++) tb[k] = row[x + k >= ca ? x + k - ca : 0]; pb = tb; }
            uint8x8_t r8 = vld4_u8((const uint8_t *)pr).val[0], b8 = vld4_u8((const uint8_t *)pb).val[2];
            uint8x8_t g8 = vld4_u8((const uint8_t *)(row + x)).val[1];
            int16x8_t r = vreinterpretq_s16_u16(vmovl_u8(r8)), g = vreinterpretq_s16_u16(vmovl_u8(g8)), b = vreinterpretq_s16_u16(vmovl_u8(b8));
            if (wk) {
                uint8x8_t d = vmin_u8(vqsub_u8(r8, b8), lim);
                int16x8_t t = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(vmovl_u8(d), (uint16_t)wk), 8));
                g = vaddq_s16(g, vshrq_n_s16(vmulq_s16(vsubq_s16(r, g), t), 6));
                b = vaddq_s16(b, vshrq_n_s16(vmulq_s16(vsubq_s16(r, b), t), 6));
            }
            vst1_u8(ch[0] + x, mix3(r, g, b, mat));
            vst1_u8(ch[1] + x, mix3(r, g, b, mat + 3));
            vst1_u8(ch[2] + x, mix3(r, g, b, mat + 6));
        }
        for (int c = 0; c < 3; c++) channel_row(ch[c], fin[c], knots[c], glow, bt256[c], grain, vig + y * FW, g_vt);
        for (int x = 0; x < FW; x += 8) {
            __builtin_prefetch(o + x + 64, 1);
            uint8x8x4_t px = {{vld1_u8(fin[0] + x), vld1_u8(fin[1] + x), vld1_u8(fin[2] + x), alpha}};
            vst4_u8((uint8_t *)(o + x), px);
        }
    }
}
#else
static void knots_build(void) {}

void filter_rows(const uint32_t *src, int sstride, uint32_t *dst, int dstride, int y0, int y1) {
    int colrow[BW];
    const int ca = g_ca, vt = g_vt, wk = g_warm;
    const int m0 = mat[0], m1 = mat[1], m2 = mat[2], m3 = mat[3], m4 = mat[4], m5 = mat[5], m6 = mat[6], m7 = mat[7], m8 = mat[8];
    const int b0 = bt256[0], b1 = bt256[1], b2 = bt256[2];
    for (int y = y0; y < y1; y++) {
        int f = 2 * y - 7; if (f < 0) f = 0;
        int yb = f >> 4, wy = f & 15;
        if (yb >= BH - 1) { yb = BH - 2; wy = 15; }
        const uint8_t *r0 = bloom + yb * BW, *r1 = r0 + BW;
        for (int bx = 0; bx < BW; bx++) colrow[bx] = (r0[bx] * (16 - wy) + r1[bx] * wy) >> 4;

        const uint32_t *row = src + y * sstride;
        uint32_t *o = dst + y * dstride;
        const int8_t *nrow = noise + ((y + noy) & 255) * 256;
        const uint8_t *vrow = vig + y * FW;
        for (int x = 0; x < FW; x++) {
            int xr = x + ca; if (xr >= FW) xr = FW - 1;
            int xb = x - ca; if (xb < 0) xb = 0;
            int r = row[xr] & 255, g = (row[x] >> 8) & 255, b = (row[xb] >> 16) & 255;
            if (wk) warm_lift(wk, r, &g, &b);
            int R = lut[0][clamp8((m0 * r + m1 * g + m2 * b) >> 8)];
            int G = lut[1][clamp8((m3 * r + m4 * g + m5 * b) >> 8)];
            int B = lut[2][clamp8((m6 * r + m7 * g + m8 * b) >> 8)];

            int x0 = x0t[x], wx = wxt[x];
            int bl = (colrow[x0] * (16 - wx) + colrow[x0 + 1] * wx) >> 4;
            int bb;
            bb = (bl * b0) >> 8; if (bb > 255) bb = 255; R += ((255 - R) * bb) >> 8;
            bb = (bl * b1) >> 8; if (bb > 255) bb = 255; G += ((255 - G) * bb) >> 8;
            bb = (bl * b2) >> 8; if (bb > 255) bb = 255; B += ((255 - B) * bb) >> 8;

            int n = nrow[(x + nox) & 255], v = vrow[x];
            R += n; R += ((vt - R) * v) >> 8;
            G += n; G += ((vt - G) * v) >> 8;
            B += n; B += ((vt - B) * v) >> 8;
            o[x] = 0xFF000000u | ((uint32_t)clamp8(B) << 16) | ((uint32_t)clamp8(G) << 8) | (uint32_t)clamp8(R);
        }
    }
}
#endif
