/* lily cam: an ethereal 2000s camera for PS Vita. Full-screen viewfinder.
 *
 *   R / X       shutter, or start / stop recording in video mode
 *   L           photo / video mode
 *   right/left  next / previous look
 *   up / down   exposure (EV)      TRIANGLE   gallery
 *   SQUARE      grid               CIRCLE     flip camera
 *   SELECT      hide / show UI     START      exit
 *
 * Touch: tap a thumbnail to pick a look, swipe the picture sideways to change look,
 * touch the picture and drag up/down for exposure, round buttons on the right for
 * video / gallery / flip / grid / night (night is touch only), round button to shoot.
 *
 * The camera runs at 60 fps when the sensor allows it (30 fps fallback).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/camera.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vita2d.h>
#include "filter.h"
#include "save.h"
#include "record.h"
#include "ui.h"
#include "gallery.h"
#include "fast.h"
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <psp2/motion.h>

#define FEED_Y 2
#define FEED_S 1.5f

/* look picker: tile 0 = no filter, tiles 1..LOOK_COUNT = looks */
#define TILES (LOOK_COUNT + 1)
#define TILE_W 80
#define TILE_H 45
#define TILE_GAP 6
#define ROW_X 40
#define ROW_Y 452
#define SHUT_X 884
#define SHUT_Y 482
#define SHUT_R 32
#define SIDE_X 896
#define SIDE_R 24
#define EV_PX 40 /* drag distance for 1.0 EV */

enum { CTL_NONE, CTL_SHUTTER, CTL_VIDEO, CTL_GALLERY, CTL_FLIP, CTL_GRID, CTL_NIGHT, CTL_TILE };
static const struct { int id, y; } SIDE[] = {{CTL_VIDEO, 136}, {CTL_GALLERY, 192}, {CTL_FLIP, 248}, {CTL_GRID, 304}, {CTL_NIGHT, 360}};
#define SIDE_N 5

/* the camera's exposure steps (sceCameraSetEV takes tenths of a stop) */
static const int EV_STEPS[] = {-20, -17, -15, -13, -10, -7, -5, -3, 0, 3, 5, 7, 10, 13, 15, 17, 20};
#define EV_N 17

/* one read-only byte the linker places just past a page boundary at the end of
 * the code segment, leaving room for vita-elf-create (see lilycam.ld) */
__attribute__((section(".lilycam_pad_in"), used)) static const char lilycam_pad = 0;

static uint32_t *work, *outbuf;
static vita2d_texture *tex[2], *thumbs, *fade_top, *fade_bot;
static int cur_tex = 0, have_frame = 0;
vita2d_pgf *font;

/* ---------- camera ---------- */
static SceUID cam_block = -1;
static void *cam_base;
static int cam_dev = SCE_CAMERA_DEVICE_BACK, cam_ok = 0, cam_crop = 0, cam_fps = 0;
static int ev = 0, night = 0;
static int rot = 0; /* how the Vita is held, see orientation_update() */

static int cam_try(int dev, int res, int fps) {
    SceCameraInfo info;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    info.priority = SCE_CAMERA_PRIORITY_SHARE;
    info.format = SCE_CAMERA_FORMAT_ABGR;
    info.resolution = res;
    info.framerate = fps;
    info.sizeIBase = FW * (res == SCE_CAMERA_RESOLUTION_640_480 ? 480 : FH) * 4;
    info.pitch = 0;
    info.pIBase = cam_base;
    if (sceCameraOpen(dev, &info) < 0) return 0;
    if (sceCameraStart(dev) < 0) { sceCameraClose(dev); return 0; }
    /* both cameras deliver an upright, unmirrored picture like this; the selfie mirror
     * depends on how the Vita is held, so ev_copy() does it */
    sceCameraSetReverse(dev, SCE_CAMERA_REVERSE_OFF);
    cam_fps = fps;
    return 1;
}

/* Exposure is applied in software: sceCameraSetEV had no visible effect on device.
 * Gain happens in (approximate) linear light, with a soft shoulder when brightening
 * so pushed highlights bloom out instead of hard-clipping. ev is in tenths of a stop. */
static uint8_t ev_lut[256];
static int ev_lut_for = 0;

static void ev_build(int v) {
    float gain = powf(2.f, v / 10.f), knee = .7f;
    for (int i = 0; i < 256; i++) {
        float x = powf(i / 255.f, 2.2f) * gain;
        if (gain > 1.f && x > knee) x = knee + (1.f - knee) * (1.f - expf(-(x - knee) / (1.f - knee)));
        if (x > 1.f) x = 1.f;
        ev_lut[i] = (uint8_t)(powf(x, 1.f / 2.2f) * 255.f + .5f);
    }
    ev_lut_for = v;
}

/* A mirror swaps the viewer's left and right: that's the columns when the Vita is held
 * horizontally, but the rows when it's held vertically (columns there = upside down). */
enum { MIRROR_NONE, MIRROR_COLS, MIRROR_ROWS };
static int mirror_for(int front, int r) { return !front ? MIRROR_NONE : r & 1 ? MIRROR_ROWS : MIRROR_COLS; }

static inline void ev_row(uint32_t *d) {
    for (int x = 0; x < FW; x++) {
        uint32_t p = d[x];
        d[x] = (p & 0xFF000000u) | (uint32_t)ev_lut[p & 255] | (uint32_t)ev_lut[(p >> 8) & 255] << 8 | (uint32_t)ev_lut[(p >> 16) & 255] << 16;
    }
}

/* the front camera's mirror and the exposure, in place. A mirror of rows works on pairs
 * (y and its opposite), so there y runs over half the picture. */
static void fix_rows(uint32_t *img, int mirror, int y0, int y1) {
    for (int y = y0; y < y1; y++) {
        uint32_t *d = img + y * FW;
        if (mirror == MIRROR_COLS) {
            uint32_t *l = d, *r = d + FW;
#ifdef __ARM_NEON
            while (l < r) {
                r -= 4;
                __builtin_prefetch(l + 64, 1);
                __builtin_prefetch(r - 64, 1);
                uint32x4_t p = vrev64q_u32(vld1q_u32(l)), q = vrev64q_u32(vld1q_u32(r));
                vst1q_u32(l, vcombine_u32(vget_high_u32(q), vget_low_u32(q)));
                vst1q_u32(r, vcombine_u32(vget_high_u32(p), vget_low_u32(p)));
                l += 4;
            }
#else
            while (l < --r) { uint32_t p = *l; *l++ = *r; *r = p; }
#endif
        } else if (mirror == MIRROR_ROWS) {
            uint32_t line[FW], *o = img + (FH - 1 - y) * FW;
            memcpy(line, d, FW * 4); memcpy(d, o, FW * 4); memcpy(o, line, FW * 4);
            if (ev) ev_row(o);
        }
        if (ev) ev_row(d);
    }
}

static void cam_apply(void) {
    if (!cam_ok) return;
    sceCameraSetNightmode(cam_dev, night ? SCE_CAMERA_NIGHTMODE_LESS10 : SCE_CAMERA_NIGHTMODE_OFF);
}

/* a camera that was just opened first gives the old one's last picture, then black ones: ignored until this time */
static uint64_t cam_ready;
static int cam_open(int dev) {
    /* 640x360 is the sensor's 16:9 mode; fall back to 640x480 cropped to 16:9.
     * 60 fps first at either size, 30 fps only if the sensor refuses 60. */
    static const int fps[2] = {SCE_CAMERA_FRAMERATE_60_FPS, SCE_CAMERA_FRAMERATE_30_FPS};
    int ok = 0;
    for (int i = 0; i < 2 && !ok; i++) {
        if (cam_try(dev, SCE_CAMERA_RESOLUTION_640_360, fps[i])) { cam_crop = 0; ok = 1; }
        else if (cam_try(dev, SCE_CAMERA_RESOLUTION_640_480, fps[i])) { cam_crop = (480 - FH) / 2; ok = 1; }
    }
    cam_ok = ok;
    cam_ready = sceKernelGetProcessTimeWide() + 400000;
    cam_apply();
    return ok;
}

static void cam_close(int dev) { sceCameraStop(dev); sceCameraClose(dev); }

/* ---------- filter workers (3 cores: main + 2) ---------- */
static SceUID sem_go[2], sem_done[2], workers[2];
static volatile int quit_workers = 0;

/* Rows are shared out in small batches rather than thirds, so a core that is also busy
 * with the recorder just does fewer of them. */
static void (*job)(int y0, int y1);
static int job_n, job_batch, job_next;

static void job_run(void) {
    for (;;) {
        int y = __atomic_fetch_add(&job_next, job_batch, __ATOMIC_RELAXED);
        if (y >= job_n) return;
        job(y, y + job_batch < job_n ? y + job_batch : job_n);
    }
}

/* fn over rows 0..n-1, `batch` at a time. job_start() sets the two workers going and
 * returns; job_join() helps with what's left and returns when all of it is done. */
static void job_start(void (*fn)(int, int), int n, int batch) {
    job = fn; job_n = n; job_batch = batch; job_next = 0;
    __sync_synchronize();
    sceKernelSignalSema(sem_go[0], 1);
    sceKernelSignalSema(sem_go[1], 1);
}
static void job_join(void) {
    job_run();
    sceKernelWaitSema(sem_done[0], 1, NULL);
    sceKernelWaitSema(sem_done[1], 1, NULL);
}
static void parallel(void (*fn)(int, int), int n, int batch) { job_start(fn, n, batch); job_join(); }

static int worker(SceSize args, void *argp) {
    (void)args;
    int id = *(int *)argp;
    for (;;) {
        sceKernelWaitSema(sem_go[id], 1, NULL);
        if (quit_workers) break;
        job_run();
        sceKernelSignalSema(sem_done[id], 1);
    }
    return 0;
}

static void workers_start(void) {
    for (int i = 0; i < 2; i++) {
        sem_go[i] = sceKernelCreateSema("fgo", 0, 0, 1, NULL);
        sem_done[i] = sceKernelCreateSema("fdone", 0, 0, 1, NULL);
        workers[i] = sceKernelCreateThread("filter", worker, 0x10000100, 0x4000, 0, 0, NULL);
        sceKernelStartThread(workers[i], sizeof(int), &i);
    }
}

static void workers_stop(void) {
    quit_workers = 1;
    for (int i = 0; i < 2; i++) sceKernelSignalSema(sem_go[i], 1);
    for (int i = 0; i < 2; i++) {
        sceKernelWaitThreadEnd(workers[i], NULL, NULL);
        sceKernelDeleteThread(workers[i]);
        sceKernelDeleteSema(sem_go[i]);
        sceKernelDeleteSema(sem_done[i]);
    }
}

/* where each camera frame's time goes while recording, for the log */
enum { PF_READ, PF_FIX, PF_GLOW, PF_FILTER, PF_WAIT, PF_SHOW, PF_THUMBS, PF_DRAW, PF_SWAP, PF_COUNT };
static uint32_t pf_us[PF_COUNT], pf_n;
static uint64_t pf_t;
static void pf_mark(int i) { uint64_t t = sceKernelGetProcessTimeWide(); pf_us[i] += (uint32_t)(t - pf_t); pf_t = t; }

static int frame_mirror;
static const uint32_t *shown; /* the finished picture on screen: what a photo saves */
static void job_fix(int y0, int y1) { fix_rows(work, frame_mirror, y0, y1); }
static void job_luma(int y0, int y1) { filter_luma(work, FW, y0, y1); }
static void job_filter(int y0, int y1) { filter_rows(work, FW, outbuf, FW, y0, y1); }

/* One camera frame goes through in two halves. frame_begin() reads it and leaves the two
 * workers filtering while the main thread draws the interface; frame_finish(), at the top
 * of the next round, helps with the rest, hands it to the recorder and puts it on screen. */
enum { NO_FRAME, FRAME_RAW, FRAME_FILTERED };
static int pending = NO_FRAME;
static int frame_rot, shown_rot; /* how the Vita was held for the frame in work / on screen */

static void frame_begin(const uint32_t *cam, int mirror, int sel) {
    pf_n++;
    pf_t = sceKernelGetProcessTimeWide();
    fast_copy(work, cam, FW * FH * 4);
    pf_mark(PF_READ);
    if (ev && ev_lut_for != ev) ev_build(ev);
    frame_mirror = mirror;
    frame_rot = rot;
    if (mirror != MIRROR_NONE || ev) parallel(job_fix, mirror == MIRROR_ROWS ? FH / 2 : FH, 20);
    pf_mark(PF_FIX);
    pending = sel > 0 ? FRAME_FILTERED : FRAME_RAW;
    if (sel > 0) {
        parallel(job_luma, FILTER_CELLS, 5);
        filter_glow();
        job_start(job_filter, FH, 10);
    }
    pf_mark(PF_GLOW);
}

static void frame_finish(void) {
    static int tile = 0;
    if (pending == NO_FRAME) return;
    const uint32_t *raw = work;
    if (pending == FRAME_FILTERED) job_join();
    else {
        uint32_t *t = work; work = outbuf; outbuf = t; /* no look: the frame as it is */
        raw = outbuf;
    }
    pending = NO_FRAME;
    pf_mark(PF_FILTER);
    shown = outbuf;
    shown_rot = frame_rot;
    outbuf = rec_frame(outbuf, frame_rot); /* swaps buffers while recording; never waits */

    vita2d_wait_rendering_done(); /* nothing below may change under the GPU's hands */
    pf_mark(PF_WAIT);
    cur_tex ^= 1;
    uint32_t *d = vita2d_texture_get_datap(tex[cur_tex]);
    int st = vita2d_texture_get_stride(tex[cur_tex]) / 4;
    if (st == FW) fast_copy(d, shown, FW * FH * 4);
    else for (int y = 0; y < FH; y++) memcpy(d + y * st, shown + y * FW, FW * 4);
    pf_mark(PF_SHOW);

    /* live colour-only previews for the picker: one per frame, taking turns, and only
     * every fourth frame while recording */
    if (!have_frame || !rec_active() || !(pf_n & 3)) {
        uint32_t *t = vita2d_texture_get_datap(thumbs);
        int ts = vita2d_texture_get_stride(thumbs) / 4;
        for (int i = have_frame ? tile : 0, n = have_frame ? 1 : TILES; n > 0; n--, i++)
            filter_thumb(i - 1, raw, FW, FW, FH, t + i * TILE_H * ts, ts, TILE_W, TILE_H);
        tile = (tile + 1) % TILES;
    }
    pf_mark(PF_THUMBS);
    have_frame = 1;
}

static int stop_recording(void) {
    frame_finish(); /* a frame may still be with the workers */
    int ok = rec_stop();
    if (pf_n) lily_log("cam: per frame: read %u us, mirror %u, glow %u, interface %u, wait for screen %u, rest of filter %u, wait for gpu %u, show %u, thumbs %u (%u frames)",
                       (unsigned)(pf_us[PF_READ] / pf_n), (unsigned)(pf_us[PF_FIX] / pf_n), (unsigned)(pf_us[PF_GLOW] / pf_n),
                       (unsigned)(pf_us[PF_DRAW] / pf_n), (unsigned)(pf_us[PF_SWAP] / pf_n), (unsigned)(pf_us[PF_FILTER] / pf_n),
                       (unsigned)(pf_us[PF_WAIT] / pf_n), (unsigned)(pf_us[PF_SHOW] / pf_n), (unsigned)(pf_us[PF_THUMBS] / pf_n), (unsigned)pf_n);
    return ok;
}

/* ---------- drawing helpers ---------- */
static int latin_group(unsigned int c) { return c < 0x0250; }

/* white text with a soft dark halo so it reads over any photo
 * (8 offset dark copies + a drop shadow, since text can't be blurred) */
void txt(float x, float y, float sc, int a, const char *s, int align) {
    if (align) {
        int w = vita2d_pgf_text_width(font, sc, s);
        x -= align == 1 ? w / 2 : w;  /* 1 = centre, 2 = right */
    }
    float r = sc >= 1.f ? 2.f : 1.5f;
    unsigned int halo = RGBA8(26, 18, 60, a * 38 / 100);
    static const int off[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, 1}, {-1, 1}, {1, -1}};
    /* while recording, only the four diagonal copies (a bit stronger): text is most of the interface's cost */
    int first = rec_active() ? 4 : 0;
    if (first) halo = RGBA8(26, 18, 60, a * 60 / 100);
    for (int k = first; k < 8; k++) vita2d_pgf_draw_text(font, (int)(x + off[k][0] * r), (int)(y + off[k][1] * r), halo, sc, s);
    vita2d_pgf_draw_text(font, (int)(x + 1.5f), (int)(y + 2.5f), RGBA8(18, 12, 44, a * 55 / 100), sc, s);
    vita2d_pgf_draw_text(font, (int)x, (int)y, RGBA8(255, 255, 255, a), sc, s);
}

void ring(float cx, float cy, float r, float thick, unsigned int c) {
    for (float rr = r; rr > r - thick; rr -= 1.f) {
        float px = cx + rr, py = cy;
        for (int i = 1; i <= 48; i++) {
            float a = i * 6.2831853f / 48, x = cx + cosf(a) * rr, y = cy + sinf(a) * rr;
            vita2d_draw_line(px, py, x, y, c);
            px = x; py = y;
        }
    }
}

static void arc(float cx, float cy, float r, float a0, float a1, unsigned int c) {
    float px = cx + cosf(a0) * r, py = cy + sinf(a0) * r;
    for (int i = 1; i <= 16; i++) {
        float a = a0 + (a1 - a0) * i / 16, x = cx + cosf(a) * r, y = cy + sinf(a) * r;
        vita2d_draw_line(px, py, x, y, c);
        px = x; py = y;
    }
}

void outline(float x, float y, float w, float h, float t, unsigned int c) {
    vita2d_draw_rectangle(x - t, y - t, w + 2 * t, t, c);
    vita2d_draw_rectangle(x - t, y + h, w + 2 * t, t, c);
    vita2d_draw_rectangle(x - t, y, t, h, c);
    vita2d_draw_rectangle(x + w, y, t, h, c);
}

/* moon: disc of radius r minus a disc of radius r2 offset by (ox, oy), drawn row by row */
static void crescent(float cx, float cy, float r, float ox, float oy, float r2, unsigned int c) {
    for (float dy = -r; dy <= r; dy += 1.f) {
        float ax = sqrtf(fmaxf(0.f, r * r - dy * dy)), l = -ax, rt = ax;
        float by = dy - oy;
        if (fabsf(by) < r2) {
            float bx = sqrtf(r2 * r2 - by * by), bl = ox - bx, br = ox + bx;
            if (bl > l) vita2d_draw_rectangle(cx + l, cy + dy, fminf(bl, rt) - l, 1, c);
            if (br < rt) vita2d_draw_rectangle(cx + fmaxf(br, l), cy + dy, rt - fmaxf(br, l), 1, c);
        } else {
            vita2d_draw_rectangle(cx + l, cy + dy, rt - l, 1, c);
        }
    }
}

static void sun(float x, float y, float r) {
    unsigned int c = RGBA8(255, 236, 170, 255);
    vita2d_draw_fill_circle(x, y, r, c);
    for (int i = 0; i < 8; i++) {
        float a = i * 0.7853982f;
        vita2d_draw_line(x + cosf(a) * (r + 3), y + sinf(a) * (r + 3), x + cosf(a) * (r + 7), y + sinf(a) * (r + 7), c);
    }
}

static void icon(int id, float x, float y, int on) {
    unsigned int ink = on ? RGBA8(84, 74, 150, 255) : RGBA8(255, 255, 255, 240);
    if (id == CTL_GALLERY) {
        vita2d_draw_rectangle(x - 7, y - 11, 17, 2, ink);          /* photo behind */
        vita2d_draw_rectangle(x + 8, y - 11, 2, 14, ink);
        outline(x - 11, y - 6, 18, 14, 2, ink);                     /* photo in front */
        vita2d_draw_line(x - 10, y + 7, x - 5, y + 1, ink);         /* mountains */
        vita2d_draw_line(x - 5, y + 1, x - 1, y + 5, ink);
        vita2d_draw_line(x - 1, y + 5, x + 2, y + 2, ink);
        vita2d_draw_line(x + 2, y + 2, x + 6, y + 7, ink);
        vita2d_draw_fill_circle(x + 2, y - 2, 2, ink);
    } else if (id == CTL_FLIP) {
        arc(x, y, 10, 3.61f, 6.13f, ink); arc(x, y, 9, 3.61f, 6.13f, ink);
        vita2d_draw_line(x + 10, y - 4, x + 10, y - 11, ink); vita2d_draw_line(x + 10, y - 4, x + 4, y - 6, ink);
        arc(x, y, 10, 0.47f, 2.98f, ink); arc(x, y, 9, 0.47f, 2.98f, ink);
        vita2d_draw_line(x - 10, y + 4, x - 10, y + 11, ink); vita2d_draw_line(x - 10, y + 4, x - 4, y + 6, ink);
        vita2d_draw_fill_circle(x, y, 3, ink);
    } else if (id == CTL_GRID) {
        outline(x - 10, y - 10, 20, 20, 1.5f, ink);
        for (int k = -1; k <= 1; k += 2) {
            vita2d_draw_rectangle(x + k * 3.3f, y - 10, 1.5f, 20, ink);
            vita2d_draw_rectangle(x - 10, y + k * 3.3f, 20, 1.5f, ink);
        }
    } else if (id == CTL_NIGHT) {
        crescent(x, y, 10, 5, -4, 9, ink);
    } else if (id == CTL_VIDEO) {
        outline(x - 11, y - 6, 14, 12, 2, ink);                     /* body */
        for (int k = 0; k <= 5; k++) vita2d_draw_line(x + 5, y - k * .4f, x + 11, y - k, ink); /* lens */
        for (int k = 0; k <= 5; k++) vita2d_draw_line(x + 5, y + k * .4f, x + 11, y + k, ink);
        vita2d_draw_rectangle(x + 10, y - 6, 2, 12, ink);
    }
}

static void ev_text(char *buf, int n, int v) {
    snprintf(buf, n, "%s%d.%d", v > 0 ? "+" : v < 0 ? "-" : "", abs(v) / 10, abs(v) % 10);
}

static int snap_ev(int v) {
    int best = 0;
    for (int i = 0; i < EV_N; i++) if (abs(EV_STEPS[i] - v) < abs(best - v)) best = EV_STEPS[i];
    return best;
}

static int ev_index(int v) {
    for (int i = 0; i < EV_N; i++) if (EV_STEPS[i] == v) return i;
    return 8;
}

static vita2d_texture *make_fade(int h, int a0) {
    vita2d_texture *t = vita2d_create_empty_texture(8, h);
    vita2d_texture_set_filters(t, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    uint32_t *d = vita2d_texture_get_datap(t);
    int st = vita2d_texture_get_stride(t) / 4;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < 8; x++) d[y * st + x] = RGBA8(12, 10, 24, a0 * (h - 1 - y) / (h - 1));
    return t;
}

/* ---------- orientation ----------
 * The accelerometer says which edge of the Vita points down. rot = clockwise quarter
 * turns to apply to the landscape picture so it comes out upright:
 * 0 landscape, 1 right edge down (vertical), 2 upside down, 3 left edge down (vertical).
 * It only changes once a new pose has held for a moment, and is kept while the Vita
 * lies flat (pointing at a table or the sky says nothing about up). */

static void orientation_update(void) {
    static int cand = 0, hold = 0;
    SceMotionSensorState ms;
    if (sceMotionGetSensorState(&ms, 1) < 0) return;
    float ax = ms.accelerometer.x, ay = ms.accelerometer.y;
    if (ax * ax + ay * ay < .35f) { hold = 0; return; } /* flat */
    int c;
    /* the vector points at the ground (x right, y up). Checked on device: with the signs
     * the other way round, back camera clips shot horizontally were saved upside down */
    if (fabsf(ax) > fabsf(ay) * 1.4f) c = ax > 0 ? 1 : 3;
    else if (fabsf(ay) > fabsf(ax) * 1.4f) c = ay > 0 ? 2 : 0;
    else { hold = 0; return; } /* diagonal: wait */
    if (c == rot) { hold = 0; return; }
    if (c != cand) { cand = c; hold = 0; }
    if (++hold >= 12) { rot = c; hold = 0; }
}

/* a small arrow on the edge that will be the top of the photo (vertical / upside down only) */
static void draw_up_arrow(void) {
    if (!rot) return;
    float fw = FW * FEED_S, fh = FH * FEED_S, cx = fw / 2, cy = FEED_Y + fh / 2;
    float x, y, dx, dy; /* tip and direction */
    if (rot == 1)      { x = 18;      y = cy;     dx = -1; dy = 0; }
    else if (rot == 3) { x = fw - 90; y = cy;     dx = 1;  dy = 0; }
    else               { x = cx;      y = fh - 6; dx = 0;  dy = 1; }
    unsigned int c = RGBA8(255, 255, 255, 220);
    for (int i = 0; i < 14; i++) { /* filled triangle pointing (dx, dy) */
        float w = i * .8f, bx = x - dx * i, by = y - dy * i;
        vita2d_draw_line(bx - dy * w, by - dx * w, bx + dy * w, by + dx * w, c);
    }
    vita2d_draw_line(x - dx * 13, y - dy * 13, x - dx * 30, y - dy * 30, c);
    vita2d_draw_line(x - dx * 13 + dy, y - dy * 13 + dx, x - dx * 30 + dy, y - dy * 30 + dx, c);
}

/* ---------- remembered settings ----------
 * look, grid and night mode, kept in a small text file. Looks go by name, so adding or
 * reordering looks later doesn't change which one comes back. */
#define SETTINGS "ux0:data/lilycam/settings.txt"

static void settings_load(int *sel, int *grid) {
    char b[256], look[32] = "";
    SceUID fd = sceIoOpen(SETTINGS, SCE_O_RDONLY, 0);
    if (fd < 0) return; /* first start */
    int n = sceIoRead(fd, b, sizeof b - 1), v;
    sceIoClose(fd);
    b[n > 0 ? n : 0] = 0;
    char *p;
    if ((p = strstr(b, "look=")) && sscanf(p, "look=%31s", look) == 1) {
        if (!strcmp(look, "none")) *sel = 0;
        for (int i = 0; i < LOOK_COUNT; i++) if (!strcmp(look, LOOKS[i].name)) *sel = i + 1;
    }
    if ((p = strstr(b, "grid=")) && sscanf(p, "grid=%d", &v) == 1 && v >= 0 && v < 3) *grid = v;
    if ((p = strstr(b, "night=")) && sscanf(p, "night=%d", &v) == 1) night = v != 0;
}

/* call every frame: saves about a second after the last change, so flicking through
 * looks doesn't hammer the card and closing the app from the home screen loses nothing */
static void settings_tick(int sel, int grid, int now) {
    static int saved = -1, last = -1, wait = 0;
    int cur = sel * 8 + grid * 2 + night;
    if (saved < 0) saved = last = cur;
    if (cur != last) { last = cur; wait = 60; }
    if (cur == saved || (!now && wait-- > 0)) return;
    char b[96];
    int n = snprintf(b, sizeof b, "look=%s\ngrid=%d\nnight=%d\n", sel ? LOOKS[sel - 1].name : "none", grid, night);
    SceUID fd = sceIoOpen(SETTINGS, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) { sceIoWrite(fd, b, n); sceIoClose(fd); }
    saved = cur; /* even if it failed: don't retry every frame */
}

/* ---------- main ---------- */
int main(void) {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceMotionStartSampling();

    vita2d_init();
    vita2d_set_clear_color(RGBA8(0, 0, 0, 255));
    vita2d_system_pgf_config cfg[] = {{SCE_FONT_LANGUAGE_LATIN, latin_group}, {SCE_FONT_LANGUAGE_JAPANESE, NULL}};
    font = vita2d_load_system_pgf(2, cfg);
    if (!font) font = vita2d_load_default_pgf();

    for (int i = 0; i < 2; i++) {
        tex[i] = vita2d_create_empty_texture(FW, FH);
        vita2d_texture_set_filters(tex[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    }
    thumbs = vita2d_create_empty_texture(TILE_W, TILE_H * TILES);
    fade_top = make_fade(96, 70);
    fade_bot = make_fade(134, 80);
    /* bottom fade runs the other way: flip it */
    {
        uint32_t *d = vita2d_texture_get_datap(fade_bot);
        int st = vita2d_texture_get_stride(fade_bot) / 4, h = 134;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < 8; x++) d[y * st + x] = RGBA8(12, 10, 24, 80 * y / (h - 1));
    }

    work = memalign(64, FW * FH * 4);
    outbuf = memalign(64, FW * FH * 4);
    cam_block = sceKernelAllocMemBlock("camera", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 256 * 1024 * 5, NULL);
    sceKernelGetMemBlockBase(cam_block, &cam_base);

    filter_init();
    save_init();
    if (cam_block >= 0) fast_init(cam_base, work, FW * FH * 4);
    rec_init();
    workers_start();

    int sel = 1, grid = 0, ui = 1, shots = 0, gallery = 0, video = 0, clips = 0, blink = 0;
    int want_shot = 0, retry = 0, inactive = 0, toast = 0, press_anim = 0, ring_t = 0;
    float flash = 0.f, ring_x = W / 2, ring_y = 220, lift[TILES];
    for (int i = 0; i < TILES; i++) lift[i] = 0;
    const char *toast_msg = "";
    uint64_t last_frame = (uint64_t)-1, fps_t = 0;
    int fps_n = 0, fps = 0; /* camera frames shown in the last second */
    settings_load(&sel, &grid);
    if (sel > 0) filter_set_look(sel - 1);
    cam_open(cam_dev);

    SceCtrlData pad, old;
    memset(&old, 0, sizeof old);
    struct { int on, x0, y0, x, y, ev0, ev_drag, ctl, tile; } drag = {0};
    SceDateTime now;

    for (;;) {
        frame_finish(); /* before anything below can change the look, the camera or the clip */
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        unsigned int pressed = pad.buttons & ~old.buttons;
        old = pad;
        if (pressed & SCE_CTRL_START) break;
        sceRtcGetCurrentClockLocalTime(&now);

        orientation_update();

        /* ---- touch: track one finger, act on release (or while dragging exposure) ---- */
        SceTouchData td;
        int tap = 0, swipe = 0, tap_ctl = CTL_NONE, tap_tile = -1, tx = 0, ty = 0;
        if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) < 0) td.reportNum = 0;

        /* ---- gallery: it handles its own buttons and touch ---- */
        if (gallery) {
            if (!gallery_update(pressed, &td)) { gallery = 0; gallery_close(); memset(&drag, 0, sizeof drag); }
            vita2d_start_drawing();
            vita2d_clear_screen();
            if (gallery) gallery_draw();
            vita2d_end_drawing();
            vita2d_swap_buffers();
            continue;
        }

        if (td.reportNum > 0) {
            int x = td.report[0].x / 2, y = td.report[0].y / 2;
            if (!drag.on) {
                drag.on = 1; drag.x0 = drag.x = x; drag.y0 = drag.y = y; drag.ev0 = ev; drag.ev_drag = 0; drag.ctl = CTL_NONE; drag.tile = -1;
                if (!gallery && ui) {
                    if (hypotf(x - SHUT_X, y - SHUT_Y) <= SHUT_R + 6) drag.ctl = CTL_SHUTTER;
                    for (int i = 0; i < SIDE_N; i++) if (hypotf(x - SIDE_X, y - SIDE[i].y) <= SIDE_R + 6) drag.ctl = SIDE[i].id;
                    for (int i = 0; i < TILES; i++) {
                        int bx = ROW_X + i * (TILE_W + TILE_GAP);
                        if (x >= bx - 4 && x <= bx + TILE_W + 4 && y >= ROW_Y - 12 && y <= ROW_Y + TILE_H + 30) { drag.ctl = CTL_TILE; drag.tile = i; }
                    }
                }
            }
            drag.x = x; drag.y = y;
            int dx = x - drag.x0, dy = y - drag.y0;
            if (!gallery && drag.ctl == CTL_NONE) {
                if (!drag.ev_drag && abs(dy) > 10 && abs(dy) > abs(dx)) {
                    drag.ev_drag = 1;
                    if (ring_t <= 0) { ring_x = drag.x0; ring_y = drag.y0; }
                }
                if (drag.ev_drag) {
                    int v = snap_ev(drag.ev0 - dy * 10 / EV_PX);
                    if (v != ev) { ev = v; cam_apply(); }
                    ring_t = 150;
                }
            }
        } else if (drag.on) {
            drag.on = 0;
            int dx = drag.x - drag.x0, dy = drag.y - drag.y0;
            if (!drag.ev_drag) {
                if (drag.ctl != CTL_NONE && hypotf(dx, dy) < 20) { tap_ctl = drag.ctl; tap_tile = drag.tile; }
                else if (drag.ctl == CTL_NONE && abs(dx) > 80 && abs(dx) > abs(dy) * 3 / 2) swipe = dx < 0 ? 1 : -1;
                else if (drag.ctl == CTL_NONE && hypotf(dx, dy) < 20) { tap = 1; tx = drag.x0; ty = drag.y0; }
            }
        }

        /* ---- camera controls ---- */
        int look_before = sel;
        if (pressed & SCE_CTRL_RIGHT) sel = (sel + 1) % TILES;
        if (pressed & SCE_CTRL_LEFT) sel = (sel + TILES - 1) % TILES;
        if (swipe) sel = (sel + swipe + TILES) % TILES;
        if (tap_ctl == CTL_TILE) sel = tap_tile;
        if (pressed & (SCE_CTRL_UP | SCE_CTRL_DOWN)) {
            int i = ev_index(ev) + ((pressed & SCE_CTRL_UP) ? 1 : -1);
            ev = EV_STEPS[i < 0 ? 0 : i >= EV_N ? EV_N - 1 : i];
            cam_apply();
            if (ring_t <= 0) { ring_x = W / 2; ring_y = 220; }
            ring_t = 150;
        }
        if ((pressed & SCE_CTRL_SQUARE) || tap_ctl == CTL_GRID) grid = (grid + 1) % 3;
        if (tap_ctl == CTL_NIGHT) { night = !night; cam_apply(); }
        if ((pressed & SCE_CTRL_SELECT)) ui = !ui;
        if (((pressed & SCE_CTRL_LTRIGGER) || tap_ctl == CTL_VIDEO) && !rec_active()) video = !video;
        if ((pressed & (SCE_CTRL_RTRIGGER | SCE_CTRL_CROSS)) || tap_ctl == CTL_SHUTTER) want_shot = 1;
        if (tap) {
            if (!ui) ui = 1;
            else { ring_x = tx; ring_y = ty; ring_t = 150; }
        }
        if ((pressed & SCE_CTRL_TRIANGLE) || tap_ctl == CTL_GALLERY) {
            if (rec_active()) { stop_recording(); clips++; }
            gallery = 1; save_wait_files(); gallery_open(); continue;
        }
        if ((pressed & SCE_CTRL_CIRCLE) || tap_ctl == CTL_FLIP) {
            if (cam_ok) cam_close(cam_dev);
            cam_dev = cam_dev == SCE_CAMERA_DEVICE_BACK ? SCE_CAMERA_DEVICE_FRONT : SCE_CAMERA_DEVICE_BACK;
            cam_open(cam_dev);
            last_frame = (uint64_t)-1;
        }
        if (sel != look_before && sel > 0) filter_set_look(sel - 1);
        settings_tick(sel, grid, 0);

        int new_frame = 0;
        /* ---- camera: grab a new frame if one is ready, recover after suspend ---- */
        if (!cam_ok) {
            if (++retry > 120) { retry = 0; cam_open(cam_dev); }
        } else if (sceCameraIsActive(cam_dev) > 0) {
            inactive = 0;
            SceCameraRead rd;
            memset(&rd, 0, sizeof rd);
            rd.size = sizeof rd;
            rd.mode = 1; /* don't block: keep the UI at 60 fps */
            if (sceCameraRead(cam_dev, &rd) >= 0 && (rd.frame != last_frame || rd.frame == 0) && sceKernelGetProcessTimeWide() >= cam_ready) {
                last_frame = rd.frame;
                frame_begin((const uint32_t *)((uint8_t *)cam_base + cam_crop * FW * 4), mirror_for(cam_dev == SCE_CAMERA_DEVICE_FRONT, rot), sel);
                new_frame = 1;
                fps_n++;
                uint64_t t = sceKernelGetProcessTimeWide();
                if (t - fps_t >= 1000000) { fps = (int)((fps_n * 1000000ull + (t - fps_t) / 2) / (t - fps_t)); fps_n = 0; fps_t = t; }
            }
        } else if (++inactive > 60) {
            inactive = 0;
            cam_close(cam_dev);
            cam_open(cam_dev);
        }

        /* video mode: the shutter starts / stops recording */
        static char err_msg[96];
        if (want_shot && video) {
            want_shot = 0;
            press_anim = 8;
            if (rec_active()) {
                int ok = stop_recording();
                if (ok) clips++;
                snprintf(err_msg, sizeof err_msg, "couldn't save video  ·  error %08X", (unsigned)rec_last_error);
                toast_msg = ok ? "video saved  ·  ux0:data/lilycam/videos" : err_msg;
                toast = 120;
            } else if (!rec_start(cam_fps, rot)) {
                snprintf(err_msg, sizeof err_msg, "can't record  ·  error %08X", (unsigned)rec_last_error);
                toast_msg = err_msg;
                toast = 120;
            } else {
                memset(pf_us, 0, sizeof pf_us);
                pf_n = 0;
                if (rec_mic_muted()) {
                    toast_msg = "microphone is muted  ·  hold PS to unmute it";
                    toast = 240;
                }
            }
        }
        if (rec_full()) {
            if (stop_recording()) clips++;
            toast_msg = "max length reached  ·  video saved";
            toast = 120;
        }

        if (want_shot && have_frame) {
            want_shot = 0;
            frame_finish(); /* the workers may be filtering into the picture on screen */
            if (save_photo(shown, shown_rot)) flash = .9f;
            else { toast_msg = "still saving the last ones"; toast = 60; }
            press_anim = 8;
        }
        int photo_err = 0, photo = save_result(&photo_err);
        if (photo >= 0) {
            if (photo != SAVE_FAILED) shots++;
            snprintf(err_msg, sizeof err_msg, "kept in app gallery only  ·  photos error %08X", (unsigned)photo_err);
            toast_msg = photo == SAVE_GALLERY ? "saved to photos  ·  保存しました"
                      : photo == SAVE_FILE    ? err_msg
                                              : "couldn't save  ·  保存できません";
            toast = 90;
        }

        /* ---- draw ---- */
        char buf[128];
        vita2d_start_drawing();
        vita2d_clear_screen();

        if (have_frame) vita2d_draw_texture_scale(tex[cur_tex], 0, FEED_Y, FEED_S, FEED_S);
        else txt(W / 2, H / 2, 1.f, 220, cam_ok ? "waking the camera…" : "no camera  ·  カメラなし", 1);

        /* composition grid: on screen only, never saved */
        if (grid) {
            int n = grid == 1 ? 3 : 4;
            float fw = FW * FEED_S, fh = FH * FEED_S;
            for (int i = 1; i < n; i++) {
                float x = roundf(fw * i / n), y = roundf(FEED_Y + fh * i / n);
                vita2d_draw_rectangle(x + 1, FEED_Y, 1, fh, RGBA8(40, 30, 90, 70));
                vita2d_draw_rectangle(x, FEED_Y, 1, fh, RGBA8(255, 255, 255, 150));
                vita2d_draw_rectangle(0, y + 1, fw, 1, RGBA8(40, 30, 90, 70));
                vita2d_draw_rectangle(0, y, fw, 1, RGBA8(255, 255, 255, 150));
            }
        }

        if (ui) {
            vita2d_draw_texture_scale(fade_top, 0, 0, W / 8.f, 1.f);
            vita2d_draw_texture_scale(fade_bot, 0, H - 134, W / 8.f, 1.f);

            /* top-left: current look */
            txt(26, 30, .62f, 215, "lily cam " LILY_VERSION "  ·  りりい・かめら", 0);
            if (sel > 0) {
                const Look *L = &LOOKS[sel - 1];
                txt(26, 68, 1.45f, 255, L->name, 0);
                txt(26 + vita2d_pgf_text_width(font, 1.45f, L->name) + 12, 68, .95f, 235, L->jp, 0);
            } else {
                txt(26, 68, 1.45f, 255, "no filter", 0);
            }

            /* top-right: clock, battery, status */
            snprintf(buf, sizeof buf, "%02d:%02d", now.hour, now.minute);
            txt(894, 48, 1.4f, 255, buf, 2);
            unsigned int bw = RGBA8(255, 255, 255, 230);
            int batt = scePowerGetBatteryLifePercent();
            outline(905, 31, 28, 12, 1, bw);
            vita2d_draw_rectangle(934, 34, 3, 6, bw);
            vita2d_draw_rectangle(907, 33, 24.f * (batt < 0 ? 100 : batt) / 100, 8, bw);
            char evs[16];
            ev_text(evs, sizeof evs, ev);
            char saved[40];
            if (clips) snprintf(saved, sizeof saved, "%d saved  ·  %d %s", shots, clips, clips == 1 ? "video" : "videos");
            else snprintf(saved, sizeof saved, "%d saved", shots);
            snprintf(buf, sizeof buf, "%s  ·  %dfps%s%s%s  ·  %s",
                     cam_dev == SCE_CAMERA_DEVICE_FRONT ? "front" : "back", fps,
                     ev ? "  ·  EV " : "", ev ? evs : "",
                     night ? "  ·  night" : "", saved);
            txt(934, 72, .66f, 225, buf, 2);

            /* side buttons: gallery, flip, grid, night */
            for (int i = 0; i < SIDE_N; i++) {
                int id = SIDE[i].id, y = SIDE[i].y;
                int on = (id == CTL_GRID && grid) || (id == CTL_NIGHT && night) || (id == CTL_VIDEO && video);
                vita2d_draw_fill_circle(SIDE_X, y, SIDE_R, on ? RGBA8(255, 255, 255, 235) : RGBA8(30, 22, 70, 120));
                ring(SIDE_X, y, SIDE_R, 1.5f, on ? RGBA8(255, 255, 255, 255) : RGBA8(255, 255, 255, 200));
                icon(id, SIDE_X, y, on);
                if (id == CTL_GRID && grid) txt(SIDE_X - SIDE_R - 8, y + 5, .55f, 230, grid == 1 ? "3×3" : "4×4", 2);
            }

            /* look picker */
            for (int i = 0; i < TILES; i++) {
                int is = i == sel;
                lift[i] += ((is ? 1.f : 0.f) - lift[i]) * .25f;
                float x = ROW_X + i * (TILE_W + TILE_GAP), y = ROW_Y - lift[i] * 8;
                vita2d_draw_rectangle(x - 1, y - 1, TILE_W + 2, TILE_H + 2, RGBA8(40, 30, 90, 90));
                if (have_frame) vita2d_draw_texture_tint_part(thumbs, x, y, 0, i * TILE_H, TILE_W, TILE_H, RGBA8(255, 255, 255, is ? 255 : 200));
                outline(x, y, TILE_W, TILE_H, is ? 2 : 1, is ? RGBA8(255, 255, 255, 255) : RGBA8(255, 255, 255, 110));
                txt(x + TILE_W / 2, ROW_Y + TILE_H + 24, is ? .74f : .66f, is ? 255 : 210, i == 0 ? "off" : LOOKS[i - 1].name, 1);
            }

            /* shutter */
            ring(SHUT_X, SHUT_Y, SHUT_R, 3, RGBA8(255, 255, 255, 240));
            float k = press_anim > 0 ? .9f : 1.f;
            if (!video) {
                vita2d_draw_fill_circle(SHUT_X, SHUT_Y, (SHUT_R - 7) * k, RGBA8(255, 255, 255, 215));
            } else if (!rec_active()) {
                vita2d_draw_fill_circle(SHUT_X, SHUT_Y, (SHUT_R - 7) * k, RGBA8(255, 70, 100, 235));
            } else { /* stop square */
                float q = 12 * k;
                vita2d_draw_rectangle(SHUT_X - q, SHUT_Y - q, 2 * q, 2 * q, RGBA8(255, 70, 100, 235));
            }
            txt(SHUT_X, SHUT_Y + SHUT_R + 26, .62f, 210, video ? "rec · R · ×" : "R · ×", 1);
        }
        if (press_anim > 0) press_anim--;
        if (ui && !rec_active()) draw_up_arrow();

        /* recording: blinking dot + timer, top centre */
        if (rec_active()) {
            unsigned int secs = (unsigned int)(rec_elapsed_us() / 1000000u);
            blink = (blink + 1) % 60;
            if (blink < 40) vita2d_draw_fill_circle(W / 2 - 62, 40, 7, RGBA8(255, 70, 100, 255));
            snprintf(buf, sizeof buf, "REC  %02u:%02u", secs / 60, secs % 60);
            txt(W / 2 - 46, 48, .95f, 255, buf, 0);
            if (!rec_has_audio() || rec_mic_muted()) txt(W / 2, 74, .6f, 210, rec_mic_muted() ? "mic muted" : "no mic", 1);
        }

        /* exposure ring + slider */
        if (ring_t > 0) {
            int a = ring_t * 8 > 255 ? 255 : ring_t * 8;
            ring(ring_x, ring_y, 36, 1.5f, RGBA8(255, 255, 255, a * 230 / 255));
            float sx = ring_x + 64 > 830 ? ring_x - 64 : ring_x + 64, half = 2 * EV_PX;
            vita2d_draw_rectangle(sx - 1, ring_y - half, 2, half * 2, RGBA8(255, 255, 255, a * 170 / 255));
            vita2d_draw_rectangle(sx - 5, ring_y, 10, 1.5f, RGBA8(255, 255, 255, a * 220 / 255));
            float ky = ring_y - ev / 10.f * EV_PX;
            sun(sx, ky, 7);
            char evs[16];
            ev_text(evs, sizeof evs, ev);
            txt(sx + (sx > ring_x ? 20 : -20), ky + 6, .66f, a, evs, sx > ring_x ? 0 : 2);
            if (!(drag.on && drag.ev_drag)) ring_t--;
        }

        if (flash > 0) vita2d_draw_rectangle(0, 0, W, H, RGBA8(255, 255, 255, (int)(flash * 255)));
        if (toast > 0) {
            int a = toast > 30 ? 255 : toast * 255 / 30;
            vita2d_draw_rectangle(W / 2 - 150, H / 2 - 24, 300, 46, RGBA8(255, 255, 255, a * 56 / 255));
            txt(W / 2, H / 2 + 6, .8f, a, toast_msg, 1);
            toast--;
        }
        if (flash > 0) flash = fmaxf(0.f, flash - .06f);

        vita2d_end_drawing();
        if (new_frame) pf_mark(PF_DRAW);
        vita2d_swap_buffers();
        if (new_frame) pf_mark(PF_SWAP);
    }

    if (pending == FRAME_FILTERED) job_join();
    settings_tick(sel, grid, 1);
    rec_quit(); /* finishes a recording still running */
    if (cam_ok) cam_close(cam_dev);
    workers_stop();
    save_quit(); /* photos still being saved */
    gallery_close();
    sceMotionStopSampling();
    vita2d_wait_rendering_done();
    vita2d_free_pgf(font);
    for (int i = 0; i < 2; i++) vita2d_free_texture(tex[i]);
    vita2d_free_texture(thumbs);
    vita2d_free_texture(fade_top);
    vita2d_free_texture(fade_bot);
    vita2d_fini();
    sceKernelFreeMemBlock(cam_block);
    sceKernelExitProcess(0);
    return 0;
}
