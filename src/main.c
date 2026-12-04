/* lily cam: an ethereal 2000s camera for PS Vita. Full-screen viewfinder.
 *
 *   R / X       shutter (saved straight to the Photos app)
 *   L / right   next look          left       previous look
 *   up / down   exposure (EV)      TRIANGLE   gallery
 *   SQUARE      grid               CIRCLE     flip camera
 *   SELECT      hide / show UI     START      exit
 *
 * Touch: tap a thumbnail to pick a look, swipe the picture sideways to change look,
 * touch the picture and drag up/down for exposure, round buttons on the right for
 * gallery / flip / grid / night (night is touch only), round button to shoot.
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
#include "sound.h"

#define W 960
#define H 544
#define FEED_Y 2
#define FEED_S 1.5f

/* look picker: tile 0 = no filter, tiles 1..LOOK_COUNT = looks */
#define TILES (LOOK_COUNT + 1)
#define TILE_W 88
#define TILE_H 50
#define TILE_GAP 8
#define ROW_X 40
#define ROW_Y 452
#define SHUT_X 884
#define SHUT_Y 482
#define SHUT_R 32
#define SIDE_X 896
#define SIDE_R 24
#define EV_PX 40 /* drag distance for 1.0 EV */

enum { CTL_NONE, CTL_SHUTTER, CTL_GALLERY, CTL_FLIP, CTL_GRID, CTL_NIGHT, CTL_TILE };
static const struct { int id, y; } SIDE[] = {{CTL_GALLERY, 150}, {CTL_FLIP, 212}, {CTL_GRID, 274}, {CTL_NIGHT, 336}};
#define SIDE_N 4

/* the camera's exposure steps (sceCameraSetEV takes tenths of a stop) */
static const int EV_STEPS[] = {-20, -17, -15, -13, -10, -7, -5, -3, 0, 3, 5, 7, 10, 13, 15, 17, 20};
#define EV_N 17

/* one read-only byte the linker places just past a page boundary at the end of
 * the code segment, leaving room for vita-elf-create (see lilycam.ld) */
__attribute__((section(".lilycam_pad_in"), used)) static const char lilycam_pad = 0;

static uint32_t *work, *outbuf;
static vita2d_texture *tex[2], *thumbs, *fade_top, *fade_bot;
static int cur_tex = 0, have_frame = 0;
static vita2d_pgf *font;

/* ---------- camera ---------- */
static SceUID cam_block = -1;
static void *cam_base;
static int cam_dev = SCE_CAMERA_DEVICE_BACK, cam_ok = 0, cam_crop = 0;
static int ev = 0, night = 0;

static int cam_try(int dev, int res) {
    SceCameraInfo info;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    info.priority = SCE_CAMERA_PRIORITY_SHARE;
    info.format = SCE_CAMERA_FORMAT_ABGR;
    info.resolution = res;
    info.framerate = SCE_CAMERA_FRAMERATE_30_FPS;
    info.sizeIBase = FW * (res == SCE_CAMERA_RESOLUTION_640_480 ? 480 : FH) * 4;
    info.pitch = 0;
    info.pIBase = cam_base;
    if (sceCameraOpen(dev, &info) < 0) return 0;
    if (sceCameraStart(dev) < 0) { sceCameraClose(dev); return 0; }
    sceCameraSetReverse(dev, dev == SCE_CAMERA_DEVICE_FRONT ? SCE_CAMERA_REVERSE_MIRROR : SCE_CAMERA_REVERSE_OFF);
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

/* copy a camera frame into dst, applying the exposure LUT */
static void ev_copy(uint32_t *dst, const uint32_t *src, int n) {
    if (ev == 0) { memcpy(dst, src, n * 4); return; }
    if (ev_lut_for != ev) ev_build(ev);
    for (int i = 0; i < n; i++) {
        uint32_t p = src[i];
        dst[i] = (p & 0xFF000000u) | (uint32_t)ev_lut[p & 255] | (uint32_t)ev_lut[(p >> 8) & 255] << 8 | (uint32_t)ev_lut[(p >> 16) & 255] << 16;
    }
}

static void cam_apply(void) {
    if (!cam_ok) return;
    sceCameraSetNightmode(cam_dev, night ? SCE_CAMERA_NIGHTMODE_LESS10 : SCE_CAMERA_NIGHTMODE_OFF);
}

static int cam_open(int dev) {
    /* 640x360 is the sensor's 16:9 mode; fall back to 640x480 cropped to 16:9 */
    int ok = 0;
    if (cam_try(dev, SCE_CAMERA_RESOLUTION_640_360)) { cam_crop = 0; ok = 1; }
    else if (cam_try(dev, SCE_CAMERA_RESOLUTION_640_480)) { cam_crop = (480 - FH) / 2; ok = 1; }
    cam_ok = ok;
    cam_apply();
    return ok;
}

static void cam_close(int dev) { sceCameraStop(dev); sceCameraClose(dev); }

/* ---------- filter workers (3 cores: main + 2) ---------- */
static SceUID sem_go[2], sem_done[2], workers[2];
static volatile int quit_workers = 0;

static int worker(SceSize args, void *argp) {
    (void)args;
    int id = *(int *)argp;
    int y0 = FH * (id + 1) / 3, y1 = FH * (id + 2) / 3;
    for (;;) {
        sceKernelWaitSema(sem_go[id], 1, NULL);
        if (quit_workers) break;
        filter_rows(work, FW, outbuf, FW, y0, y1);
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

static void process_frame(int sel) {
    if (sel > 0) {
        filter_prepare(work, FW);
        sceKernelSignalSema(sem_go[0], 1);
        sceKernelSignalSema(sem_go[1], 1);
        filter_rows(work, FW, outbuf, FW, 0, FH / 3);
        sceKernelWaitSema(sem_done[0], 1, NULL);
        sceKernelWaitSema(sem_done[1], 1, NULL);
    } else {
        memcpy(outbuf, work, FW * FH * 4);
    }

    cur_tex ^= 1;
    uint32_t *d = vita2d_texture_get_datap(tex[cur_tex]);
    int st = vita2d_texture_get_stride(tex[cur_tex]) / 4;
    for (int y = 0; y < FH; y++) memcpy(d + y * st, outbuf + y * FW, FW * 4);

    /* live colour-only previews for the picker */
    uint32_t *t = vita2d_texture_get_datap(thumbs);
    int ts = vita2d_texture_get_stride(thumbs) / 4;
    for (int i = 0; i < TILES; i++) filter_thumb(i - 1, work, FW, FW, FH, t + i * TILE_H * ts, ts, TILE_W, TILE_H);
    have_frame = 1;
}

/* ---------- drawing helpers ---------- */
static int latin_group(unsigned int c) { return c < 0x0250; }

/* white text with a soft dark halo so it reads over any photo
 * (8 offset dark copies + a drop shadow, since text can't be blurred) */
static void txt(float x, float y, float sc, int a, const char *s, int align) {
    if (align) {
        int w = vita2d_pgf_text_width(font, sc, s);
        x -= align == 1 ? w / 2 : w;  /* 1 = centre, 2 = right */
    }
    float r = sc >= 1.f ? 2.f : 1.5f;
    unsigned int halo = RGBA8(26, 18, 60, a * 38 / 100);
    static const int off[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, 1}, {-1, 1}, {1, -1}};
    for (int k = 0; k < 8; k++) vita2d_pgf_draw_text(font, (int)(x + off[k][0] * r), (int)(y + off[k][1] * r), halo, sc, s);
    vita2d_pgf_draw_text(font, (int)(x + 1.5f), (int)(y + 2.5f), RGBA8(18, 12, 44, a * 55 / 100), sc, s);
    vita2d_pgf_draw_text(font, (int)x, (int)y, RGBA8(255, 255, 255, a), sc, s);
}

static void ring(float cx, float cy, float r, float thick, unsigned int c) {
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

static void outline(float x, float y, float w, float h, float t, unsigned int c) {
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

/* ---------- in-app gallery ---------- */
#define GAL_MAX 2000
static char *gal_paths[GAL_MAX];
static int gal_n = 0, gal_i = 0;
static vita2d_texture *gal_tex = NULL;

static void gallery_free(void) {
    for (int i = 0; i < gal_n; i++) free(gal_paths[i]);
    gal_n = 0;
    if (gal_tex) { vita2d_wait_rendering_done(); vita2d_free_texture(gal_tex); gal_tex = NULL; }
}

static void gallery_load_current(void) {
    if (gal_tex) { vita2d_wait_rendering_done(); vita2d_free_texture(gal_tex); gal_tex = NULL; }
    if (gal_n) gal_tex = vita2d_load_JPEG_file(gal_paths[gal_i]);
}

static void gallery_open(void) {
    gallery_free();
    SceUID fd = sceIoOpen(SAVE_LIST, SCE_O_RDONLY, 0);
    if (fd >= 0) {
        int size = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
        sceIoLseek(fd, 0, SCE_SEEK_SET);
        char *buf = size > 0 ? malloc(size + 1) : NULL;
        if (buf && sceIoRead(fd, buf, size) == size) {
            buf[size] = 0;
            /* newest first, skip photos that were deleted */
            char *lines[GAL_MAX]; int n = 0;
            for (char *p = strtok(buf, "\r\n"); p && n < GAL_MAX; p = strtok(NULL, "\r\n")) lines[n++] = p;
            for (int i = n - 1; i >= 0 && gal_n < GAL_MAX; i--) {
                SceIoStat s;
                if (sceIoGetstat(lines[i], &s) >= 0) gal_paths[gal_n++] = strdup(lines[i]);
            }
        }
        free(buf);
        sceIoClose(fd);
    }
    gal_i = 0;
    gallery_load_current();
}

static void gallery_step(int d) {
    if (gal_n < 2) return;
    gal_i = (gal_i + d + gal_n) % gal_n;
    gallery_load_current();
}

static void draw_gallery(void) {
    if (gal_tex) {
        float tw = vita2d_texture_get_width(gal_tex), th = vita2d_texture_get_height(gal_tex);
        float s = fminf(W / tw, H / th);
        vita2d_draw_texture_scale(gal_tex, (W - tw * s) / 2, (H - th * s) / 2, s, s);
    }
    vita2d_draw_texture_scale(fade_top, 0, 0, W / 8.f, 1.f);
    vita2d_draw_texture_scale(fade_bot, 0, H - vita2d_texture_get_height(fade_bot), W / 8.f, 1.f);
    char buf[300];
    txt(26, 30, .62f, 215, "lily cam  ·  りりい・かめら", 0);
    if (gal_n) {
        snprintf(buf, sizeof buf, "gallery  %d / %d", gal_i + 1, gal_n);
        txt(26, 68, 1.2f, 255, buf, 0);
        const char *name = strrchr(gal_paths[gal_i], '/');
        txt(934, 48, .66f, 215, name ? name + 1 : gal_paths[gal_i], 2);
        if (!gal_tex) txt(W / 2, H / 2, .9f, 230, "can't open this photo", 1);
    } else {
        txt(26, 68, 1.2f, 255, "gallery", 0);
        txt(W / 2, H / 2, .95f, 235, "no photos yet  ·  まだ写真がありません", 1);
    }
    txt(W / 2, 524, .7f, 230, "←  →  browse        △  ○  back to camera", 1);
}

/* ---------- main ---------- */
int main(void) {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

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
    sound_init();
    workers_start();

    int sel = 1, grid = 0, ui = 1, shots = 0, gallery = 0;
    int want_shot = 0, retry = 0, inactive = 0, toast = 0, press_anim = 0, ring_t = 0;
    float flash = 0.f, ring_x = W / 2, ring_y = 220, lift[TILES];
    for (int i = 0; i < TILES; i++) lift[i] = 0;
    const char *toast_msg = "";
    uint64_t last_frame = (uint64_t)-1;
    filter_set_look(sel - 1);
    cam_open(cam_dev);

    SceCtrlData pad, old;
    memset(&old, 0, sizeof old);
    struct { int on, x0, y0, x, y, ev0, ev_drag, ctl, tile; } drag = {0};
    SceDateTime now;

    for (;;) {
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        unsigned int pressed = pad.buttons & ~old.buttons;
        old = pad;
        if (pressed & SCE_CTRL_START) break;
        sceRtcGetCurrentClockLocalTime(&now);

        /* ---- touch: track one finger, act on release (or while dragging exposure) ---- */
        SceTouchData td;
        int tap = 0, swipe = 0, tap_ctl = CTL_NONE, tap_tile = -1, tx = 0, ty = 0;
        if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) < 0) td.reportNum = 0;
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

        /* ---- gallery mode ---- */
        if (gallery) {
            if (pressed & (SCE_CTRL_RIGHT | SCE_CTRL_RTRIGGER)) gallery_step(1);
            if (pressed & (SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER)) gallery_step(-1);
            if (swipe) gallery_step(swipe);
            if (pressed & (SCE_CTRL_TRIANGLE | SCE_CTRL_CIRCLE)) { gallery = 0; gallery_free(); }
            vita2d_start_drawing();
            vita2d_clear_screen();
            if (gallery) draw_gallery();
            vita2d_end_drawing();
            vita2d_swap_buffers();
            continue;
        }

        /* ---- camera controls ---- */
        int look_before = sel;
        if (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RIGHT)) sel = (sel + 1) % TILES;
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
        if ((pressed & (SCE_CTRL_RTRIGGER | SCE_CTRL_CROSS)) || tap_ctl == CTL_SHUTTER) want_shot = 1;
        if (tap) {
            if (!ui) ui = 1;
            else { ring_x = tx; ring_y = ty; ring_t = 150; }
        }
        if ((pressed & SCE_CTRL_TRIANGLE) || tap_ctl == CTL_GALLERY) { gallery = 1; gallery_open(); continue; }
        if ((pressed & SCE_CTRL_CIRCLE) || tap_ctl == CTL_FLIP) {
            if (cam_ok) cam_close(cam_dev);
            cam_dev = cam_dev == SCE_CAMERA_DEVICE_BACK ? SCE_CAMERA_DEVICE_FRONT : SCE_CAMERA_DEVICE_BACK;
            cam_open(cam_dev);
            last_frame = (uint64_t)-1;
        }
        if (sel != look_before && sel > 0) filter_set_look(sel - 1);

        /* ---- camera: grab a new frame if one is ready, recover after suspend ---- */
        if (!cam_ok) {
            if (++retry > 120) { retry = 0; cam_open(cam_dev); }
        } else if (sceCameraIsActive(cam_dev) > 0) {
            inactive = 0;
            SceCameraRead rd;
            memset(&rd, 0, sizeof rd);
            rd.size = sizeof rd;
            rd.mode = 1; /* don't block: keep the UI at 60 fps */
            if (sceCameraRead(cam_dev, &rd) >= 0 && (rd.frame != last_frame || rd.frame == 0)) {
                last_frame = rd.frame;
                ev_copy(work, (const uint32_t *)((uint8_t *)cam_base + cam_crop * FW * 4), FW * FH);
                vita2d_wait_rendering_done();
                process_frame(sel);
            }
        } else if (++inactive > 60) {
            inactive = 0;
            cam_close(cam_dev);
            cam_open(cam_dev);
        }

        if (want_shot && have_frame) {
            want_shot = 0;
            sound_shutter();
            int r = save_photo(outbuf, FW);
            if (r != SAVE_FAILED) shots++;
            static char err_msg[96];
            snprintf(err_msg, sizeof err_msg, "kept in app gallery only  ·  photos error %08X", (unsigned)save_last_error);
            toast_msg = r == SAVE_GALLERY ? "saved to photos  ·  保存しました"
                      : r == SAVE_FILE    ? err_msg
                                          : "couldn't save  ·  保存できません";
            flash = .9f;
            toast = 90;
            press_anim = 8;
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
            txt(26, 30, .62f, 215, "lily cam  ·  りりい・かめら", 0);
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
            snprintf(buf, sizeof buf, "%s%s%s%s  ·  %d saved",
                     cam_dev == SCE_CAMERA_DEVICE_FRONT ? "front" : "back",
                     ev ? "  ·  EV " : "", ev ? evs : "",
                     night ? "  ·  night" : "", shots);
            txt(934, 72, .66f, 225, buf, 2);

            /* side buttons: gallery, flip, grid, night */
            for (int i = 0; i < SIDE_N; i++) {
                int id = SIDE[i].id, y = SIDE[i].y;
                int on = (id == CTL_GRID && grid) || (id == CTL_NIGHT && night);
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
            vita2d_draw_fill_circle(SHUT_X, SHUT_Y, (SHUT_R - 7) * (press_anim > 0 ? .9f : 1.f), RGBA8(255, 255, 255, 215));
            txt(SHUT_X, SHUT_Y + SHUT_R + 26, .62f, 210, "R · ×", 1);
        }
        if (press_anim > 0) press_anim--;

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
        vita2d_swap_buffers();
    }

    if (cam_ok) cam_close(cam_dev);
    workers_stop();
    sound_quit();
    gallery_free();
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
