#include "save.h"
#include "filter.h"
#include "fast.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <jpeglib.h>
#include <psp2/photoexport.h>
#include <psp2/sysmodule.h>
#include <psp2/rtc.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#define PHOTO_WORK_SIZE (4 * 1024 * 1024)

static void *photo_work = NULL;
static uint8_t rgb_row[SAVE_W * 3];
static uint8_t *landscape; /* the whole upscaled picture, for rotating */

#define save_log lily_log

static int save_thread(SceSize args, void *argp);
static SceUID save_sem = -1, save_id = -1;

int save_init(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/lilycam", 0777);
    sceIoMkdir(SAVE_DIR, 0777);
    int m = sceSysmoduleLoadModule(SCE_SYSMODULE_PHOTO_EXPORT);
    photo_work = memalign(64, PHOTO_WORK_SIZE);
    save_log("start v" LILY_VERSION ": load photoexport=0x%08X work=%d", (unsigned)m, photo_work != NULL);
    save_sem = sceKernelCreateSema("save", 0, 0, 64, NULL);
    /* below the camera: the viewfinder stays smooth while photos are being saved */
    if (save_sem >= 0) save_id = sceKernelCreateThread("save", save_thread, 0x10000100 + 10, 0x10000, 0, 0, NULL);
    if (save_id >= 0) sceKernelStartThread(save_id, 0, NULL);
    return photo_work != NULL;
}

/* bilinear sample of row y (in SAVE_H space) into rgb_row */
static void upscale_row(const uint32_t *frame, int stride, int y) {
    int fy = ((y * 2 + 1) * FH * 128) / SAVE_H - 128; /* 1/256 units */
    if (fy < 0) fy = 0;
    int y0 = fy >> 8, wy = fy & 255;
    if (y0 >= FH - 1) { y0 = FH - 2; wy = 255; }
    const uint32_t *r0 = frame + y0 * stride, *r1 = r0 + stride;
    for (int x = 0; x < SAVE_W; x++) {
        int fx = ((x * 2 + 1) * FW * 128) / SAVE_W - 128;
        if (fx < 0) fx = 0;
        int x0 = fx >> 8, wx = fx & 255;
        if (x0 >= FW - 1) { x0 = FW - 2; wx = 255; }
        uint32_t a = r0[x0], b = r0[x0 + 1], c = r1[x0], d = r1[x0 + 1];
        for (int ch = 0; ch < 3; ch++) {
            int s = ch * 8;
            int top = ((a >> s) & 255) * (256 - wx) + ((b >> s) & 255) * wx;
            int bot = ((c >> s) & 255) * (256 - wx) + ((d >> s) & 255) * wx;
            rgb_row[x * 3 + ch] = (uint8_t)((top * (256 - wy) + bot * wy) >> 16);
        }
    }
}

static int encode_jpeg(const uint32_t *frame, int stride, int rot, unsigned char **out, unsigned long *outsize) {
    rot &= 3;
    if (rot) {
        if (!landscape) landscape = malloc(SAVE_W * SAVE_H * 3);
        if (!landscape) return 0;
        for (int y = 0; y < SAVE_H; y++) { upscale_row(frame, stride, y); memcpy(landscape + y * SAVE_W * 3, rgb_row, SAVE_W * 3); }
    }
    int ow = rot & 1 ? SAVE_H : SAVE_W, oh = rot & 1 ? SAVE_W : SAVE_H;
    static uint8_t out_row[SAVE_W * 3];
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    *out = NULL; *outsize = 0;
    jpeg_mem_dest(&cinfo, out, outsize);
    cinfo.image_width = ow;
    cinfo.image_height = oh;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 93, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        int y = cinfo.next_scanline;
        JSAMPROW rp = rgb_row;
        if (!rot) {
            upscale_row(frame, stride, y);
        } else {
            /* output (x, y) <- landscape (lx, ly) for a clockwise turn of rot x 90° */
            for (int x = 0; x < ow; x++) {
                int lx, ly;
                if (rot == 1)      { lx = y;               ly = SAVE_H - 1 - x; }
                else if (rot == 2) { lx = SAVE_W - 1 - x;  ly = SAVE_H - 1 - y; }
                else               { lx = SAVE_W - 1 - y;  ly = x; }
                memcpy(out_row + x * 3, landscape + (ly * SAVE_W + lx) * 3, 3);
            }
            rp = out_row;
        }
        jpeg_write_scanlines(&cinfo, &rp, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    return *out != NULL && *outsize > 0;
}

static int write_file(const char *path, const void *data, unsigned long size) {
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return 0;
    int ok = sceIoWrite(fd, data, size) == (int)size;
    sceIoClose(fd);
    return ok;
}

/* ux0:data/lilycam/log.txt: one line per shot with the system's return codes,
 * so a failure on device can be read back over FTP */
void lily_log(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    SceUID fd = sceIoOpen("ux0:data/lilycam/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd < 0) return;
    sceIoWrite(fd, line, n);
    sceIoClose(fd);
}

/* ---------- background saving ----------
 * The shutter only copies the picture into a queue. A thread turns each one into a JPEG
 * in our own folder first (quick, and then the shot is safe), and exports to the Photos
 * app when no picture is waiting for that. */
#define QUEUE 6
typedef struct {
    uint32_t *frame;       /* FW x FH */
    int rot, have_own, result, error;
    SceDateTime t;
    int nth;               /* 2, 3... = more photos in the same second */
    char name[64], own[128];
    unsigned char *jpg;
    unsigned long size;
    uint32_t copy_us, jpeg_us, card_us;
} Shot;
static Shot shots[QUEUE];
/* running counts: taken and reported belong to the main thread, filed and done to the save thread */
static uint32_t taken, filed, done, reported;
static int save_stop;

static uint32_t now_us(void) { return (uint32_t)sceKernelGetProcessTimeWide(); }

/* the picture as a JPEG in SAVE_DIR: the in-app gallery reads these, and a failed export
 * can never lose the shot. Written under another name first, so the gallery never sees half a file. */
static void shot_file(Shot *s) {
    uint32_t a = now_us();
    s->have_own = 0;
    if (!encode_jpeg(s->frame, FW, s->rot, &s->jpg, &s->size)) { free(s->jpg); s->jpg = NULL; save_log("%s jpeg encode failed", s->name); return; }
    uint32_t b = now_us();
    char tmp[136];
    snprintf(tmp, sizeof tmp, "%s.tmp", s->own);
    s->have_own = write_file(tmp, s->jpg, s->size) && sceIoRename(tmp, s->own) >= 0;
    if (!s->have_own) sceIoRemove(tmp);
    s->jpeg_us = b - a;
    s->card_us = now_us() - b;
}

/* hand it to the Photos app. The param needs the SDK version the system library was
 * built for, or the export is rejected. */
static void shot_export(Shot *s) {
    s->result = SAVE_FAILED; s->error = 0;
    if (!s->jpg) return;
    uint32_t a = now_us();
    int r1 = -1, r2 = -1;
    char out[256] = {0};
    if (photo_work) {
        /* The system reads these titles as UTF-16 (the SDK header says UTF-32, but a
         * UTF-32 "lily cam" came out as a photo named "l.jpg"). The photo title
         * becomes the file name, so it must be unique per shot or the export is
         * rejected as a duplicate. */
        static uint16_t game[] = {'l','i','l','y',' ','c','a','m',0};
        static uint16_t photo[64];
        char ptitle[64], nth[16] = "";
        if (s->nth > 1) snprintf(nth, sizeof nth, " %d", s->nth);
        snprintf(ptitle, sizeof ptitle, "lily %04d%02d%02d %02d%02d%02d%s", s->t.year, s->t.month, s->t.day, s->t.hour, s->t.minute, s->t.second, nth);
        int k = 0;
        for (; ptitle[k] && k < 63; k++) photo[k] = (uint16_t)ptitle[k];
        photo[k] = 0;
        PhotoExportParam param;
        memset(&param, 0, sizeof param);
        param.version = 0x03150021;
        param.photoTitle = (const SceWChar32 *)photo;
        param.gameTitle = (const SceWChar32 *)game;
        r1 = scePhotoExportFromData(s->jpg, s->size, &param, photo_work, NULL, NULL, out, sizeof out);
        if (r1 < 0 && s->have_own) {
            memset(out, 0, sizeof out);
            r2 = scePhotoExportFromFile(s->own, &param, photo_work, NULL, NULL, out, sizeof out);
        }
        if (r1 >= 0 || r2 >= 0) s->result = SAVE_GALLERY;
    }
    if (s->result == SAVE_FAILED) {
        s->error = r2 != -1 ? r2 : r1;
        if (s->have_own) s->result = SAVE_FILE;
    }
    save_log("%s size=%lu own=%d fromData=0x%08X fromFile=0x%08X out=%s; shutter %u us, jpeg %u us, card %u us, export %u us",
             s->name, s->size, s->have_own, (unsigned)r1, (unsigned)r2, out,
             (unsigned)s->copy_us, (unsigned)s->jpeg_us, (unsigned)s->card_us, (unsigned)(now_us() - a));
    free(s->jpg);
    s->jpg = NULL;
}

/* does the next bit of saving; 0 = nothing to do */
static int save_step(void) {
    if (filed != __atomic_load_n(&taken, __ATOMIC_ACQUIRE)) {
        shot_file(&shots[filed % QUEUE]);
        __atomic_store_n(&filed, filed + 1, __ATOMIC_RELEASE);
    } else if (done != filed) {
        shot_export(&shots[done % QUEUE]);
        __atomic_store_n(&done, done + 1, __ATOMIC_RELEASE);
    } else return 0;
    return 1;
}

static int save_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    for (;;) {
        int stop = __atomic_load_n(&save_stop, __ATOMIC_ACQUIRE); /* read first: a last photo is then sure to be seen */
        if (save_step()) continue;
        if (stop) return 0;
        sceKernelWaitSema(save_sem, 1, NULL);
    }
}

int save_photo(const uint32_t *frame, int rot) {
    if (taken - reported >= QUEUE) return 0;
    uint32_t a = now_us();
    Shot *s = &shots[taken % QUEUE];
    if (!s->frame) s->frame = memalign(64, FW * FH * 4);
    if (!s->frame) return 0;
    fast_copy(s->frame, frame, FW * FH * 4);
    s->rot = rot;

    static char last[32];
    static int nth;
    char stamp[32], suffix[16] = "";
    sceRtcGetCurrentClockLocalTime(&s->t);
    snprintf(stamp, sizeof stamp, "%04d%02d%02d_%02d%02d%02d", s->t.year, s->t.month, s->t.day, s->t.hour, s->t.minute, s->t.second);
    nth = strcmp(stamp, last) ? 1 : nth + 1;
    strcpy(last, stamp);
    s->nth = nth;
    if (nth > 1) snprintf(suffix, sizeof suffix, "_%d", nth);
    snprintf(s->name, sizeof s->name, "LILY_%s%s.jpg", stamp, suffix);
    snprintf(s->own, sizeof s->own, SAVE_DIR "/LILY_%s%s.jpg", stamp, suffix);
    s->copy_us = now_us() - a;

    __atomic_store_n(&taken, taken + 1, __ATOMIC_RELEASE);
    if (save_id >= 0) sceKernelSignalSema(save_sem, 1);
    else while (save_step()) {} /* no thread: save it right here */
    return 1;
}

int save_result(int *error) {
    if (reported == __atomic_load_n(&done, __ATOMIC_ACQUIRE)) return -1;
    Shot *s = &shots[reported % QUEUE];
    if (error) *error = s->error;
    int r = s->result;
    reported++;
    return r;
}

void save_wait_files(void) {
    while (__atomic_load_n(&filed, __ATOMIC_ACQUIRE) != taken) sceKernelDelayThread(1000);
}

void save_quit(void) {
    __atomic_store_n(&save_stop, 1, __ATOMIC_RELEASE);
    if (save_id >= 0) {
        sceKernelSignalSema(save_sem, 1);
        sceKernelWaitThreadEnd(save_id, NULL, NULL);
        sceKernelDeleteThread(save_id);
        save_id = -1;
    }
    if (save_sem >= 0) { sceKernelDeleteSema(save_sem); save_sem = -1; }
    for (int i = 0; i < QUEUE; i++) { free(shots[i].frame); shots[i].frame = NULL; }
}
