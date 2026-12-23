#pragma once
#include <stdint.h>

/* Camera frame size (640x360 = the sensor's native 16:9 mode; saved upscaled to 960x544 like the stock app). */
#ifndef FW
#define FW 640
#endif
#ifndef FH
#define FH 360
#endif

/* A "look" is a pure colour grade: no overlays, frames or text.
 * Pipeline per pixel:
 *   chroma shift -> warm lift (optional) -> 3x3 colour matrix (saturation * channel mix)
 *   -> per-channel tone LUT (exposure, contrast, split-tone)
 *   -> soft highlight bloom (screen) -> luma grain -> edge haze/falloff */
typedef struct {
    const char *name, *jp;
    float sat;          /* saturation, 1 = unchanged */
    float mix[9];       /* channel mix, rows = out r,g,b */
    float exp, con;     /* exposure multiplier, contrast (<0 flattens) */
    float sh[3], hi[3]; /* black point / white point colour (0..1) */
    float mid[3];       /* midtone tint */
    int   thr;          /* bloom luma threshold */
    float bt[3], bs;    /* bloom tint, bloom strength */
    int   grain;        /* grain amplitude (0..~16) */
    int   ca;           /* chromatic shift in px */
    int   vt;           /* edge target: 0 = darken, 255 = haze to white */
    float vs;           /* edge strength */
    float warm;         /* warm lift: pulls warm tones (r > b, i.e. skin) up to their red
                         * level so they go pale/white while blues stay blue. 0 = off */
} Look;

#ifndef LOOK_COUNT
#define LOOK_COUNT 8
#endif
extern const Look LOOKS[LOOK_COUNT];

void filter_init(void);
void filter_set_look(int i);
/* Call once per frame before filter_rows (builds bloom map, grain offset). */
void filter_prepare(const uint32_t *src, int stride);
/* the same in two steps, so the first can be shared between cores: brightness of cell
 * rows by0..by1-1 (of FILTER_CELLS), then the glow from all of them */
#define FILTER_CELLS (FH / 8)
void filter_luma(const uint32_t *src, int stride, int by0, int by1);
void filter_glow(void);
/* Thread-safe: may be called in parallel on disjoint row ranges. */
void filter_rows(const uint32_t *src, int sstride, uint32_t *dst, int dstride, int y0, int y1);
/* Small colour-only preview of look i (i < 0 = no filter), nearest-neighbour
 * downscaled from a sw x sh frame into a w x h thumbnail. For the look picker. */
void filter_thumb(int i, const uint32_t *src, int sstride, int sw, int sh,
                  uint32_t *dst, int dstride, int w, int h);
