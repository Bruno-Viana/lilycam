#include "filter.h"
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
static int bt256[3], g_ca, g_vt, g_thr;
/* every look's colour matrix + tone LUT, for the live thumbnails */
static int tmat[LOOK_COUNT][9];
static uint8_t tlut[LOOK_COUNT][3][256];
static void build_tables(int i, int *m9, uint8_t (*l)[256]);
static int nox, noy;
static uint32_t rng = 2463534242u;

static uint32_t xs(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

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
    for (int i = 0; i < LOOK_COUNT; i++) build_tables(i, tmat[i], tlut[i]);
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
    for (int c = 0; c < 3; c++) bt256[c] = (int)lroundf(L->bt[c] * L->bs * 256.f);
    for (int k = 0; k < 256 * 256; k++) noise[k] = (int8_t)(base_noise[k] * L->grain / 128);
    for (int k = 0; k < FW * FH; k++) vig[k] = (uint8_t)(vigbase[k] * L->vs);
    g_ca = L->ca; g_vt = L->vt; g_thr = L->thr;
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
            int R = tlut[i][0][clamp8((m[0] * r + m[1] * g + m[2] * b) >> 8)];
            int G = tlut[i][1][clamp8((m[3] * r + m[4] * g + m[5] * b) >> 8)];
            int B = tlut[i][2][clamp8((m[6] * r + m[7] * g + m[8] * b) >> 8)];
            o[x] = 0xFF000000u | (uint32_t)B << 16 | (uint32_t)G << 8 | (uint32_t)R;
        }
    }
}

void filter_prepare(const uint32_t *src, int stride) {
    int a[BW * BH], t[BW * BH];
    for (int by = 0; by < BH; by++)
        for (int bx = 0; bx < BW; bx++) {
            int sum = 0;
            for (int yy = 0; yy < 8; yy += 2) {
                const uint32_t *row = src + (by * 8 + yy) * stride + bx * 8;
                for (int xx = 0; xx < 8; xx += 2) {
                    uint32_t p = row[xx];
                    sum += (77 * (p & 255) + 150 * ((p >> 8) & 255) + 29 * ((p >> 16) & 255)) >> 8;
                }
            }
            int l = sum >> 4;
            a[by * BW + bx] = l > g_thr ? (l - g_thr) * 255 / (255 - g_thr) : 0;
        }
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

void filter_rows(const uint32_t *src, int sstride, uint32_t *dst, int dstride, int y0, int y1) {
    int colrow[BW];
    const int ca = g_ca, vt = g_vt;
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
