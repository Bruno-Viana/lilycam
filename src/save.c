#include "save.h"
#include "filter.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <jpeglib.h>
#include <psp2/photoexport.h>
#include <psp2/sysmodule.h>
#include <psp2/rtc.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#define PHOTO_WORK_SIZE (4 * 1024 * 1024)

static void *photo_work = NULL;
static uint8_t rgb_row[SAVE_W * 3];

static void save_log(const char *fmt, ...);

int save_init(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/lilycam", 0777);
    int m = sceSysmoduleLoadModule(SCE_SYSMODULE_PHOTO_EXPORT);
    photo_work = memalign(64, PHOTO_WORK_SIZE);
    save_log("start: load photoexport=0x%08X work=%d", (unsigned)m, photo_work != NULL);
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

static int encode_jpeg(const uint32_t *frame, int stride, unsigned char **out, unsigned long *outsize) {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    *out = NULL; *outsize = 0;
    jpeg_mem_dest(&cinfo, out, outsize);
    cinfo.image_width = SAVE_W;
    cinfo.image_height = SAVE_H;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 93, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        upscale_row(frame, stride, cinfo.next_scanline);
        JSAMPROW rp = rgb_row;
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

/* the in-app gallery reads this list: one saved photo path per line, oldest first */
static void gallery_add(const char *path) {
    sceIoMkdir("ux0:data/lilycam", 0777);
    SceUID fd = sceIoOpen(SAVE_LIST, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd < 0) return;
    sceIoWrite(fd, path, strlen(path));
    sceIoWrite(fd, "\n", 1);
    sceIoClose(fd);
}

int save_last_error = 0;

/* ux0:data/lilycam/log.txt: one line per shot with the system's return codes,
 * so a failure on device can be read back over FTP */
static void save_log(const char *fmt, ...) {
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

int save_photo(const uint32_t *frame, int stride) {
    unsigned char *jpg; unsigned long size;
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/lilycam", 0777);
    sceIoMkdir("ux0:data/lilycam/photos", 0777);
    save_last_error = 0;
    if (!encode_jpeg(frame, stride, &jpg, &size)) { save_log("jpeg encode failed"); return SAVE_FAILED; }

    SceDateTime t;
    sceRtcGetCurrentClockLocalTime(&t);
    char name[64];
    snprintf(name, sizeof name, "LILY_%04d%02d%02d_%02d%02d%02d.jpg", t.year, t.month, t.day, t.hour, t.minute, t.second);

    /* 1. always keep our own copy first: the in-app gallery reads these, and a
     *    failed export can never lose the shot */
    char own[256];
    snprintf(own, sizeof own, "ux0:data/lilycam/photos/%s", name);
    int have_own = write_file(own, jpg, size);

    /* 2. hand it to the Photos app. The param needs the SDK version the system
     *    library was built for, or the export is rejected. */
    int result = SAVE_FAILED, r1 = -1, r2 = -1;
    char out[256] = {0};
    if (photo_work) {
        /* The system reads these titles as UTF-16 (the SDK header says UTF-32, but a
         * UTF-32 "lily cam" came out as a photo named "l.jpg"). The photo title
         * becomes the file name, so it must be unique per shot or the export is
         * rejected as a duplicate. */
        static uint16_t game[] = {'l','i','l','y',' ','c','a','m',0};
        static uint16_t photo[64];
        char ptitle[64];
        snprintf(ptitle, sizeof ptitle, "lily %04d%02d%02d %02d%02d%02d", t.year, t.month, t.day, t.hour, t.minute, t.second);
        int k = 0;
        for (; ptitle[k] && k < 63; k++) photo[k] = (uint16_t)ptitle[k];
        photo[k] = 0;
        PhotoExportParam param;
        memset(&param, 0, sizeof param);
        param.version = 0x03150021;
        param.photoTitle = (const SceWChar32 *)photo;
        param.gameTitle = (const SceWChar32 *)game;
        r1 = scePhotoExportFromData(jpg, size, &param, photo_work, NULL, NULL, out, sizeof out);
        if (r1 < 0 && have_own) {
            memset(out, 0, sizeof out);
            r2 = scePhotoExportFromFile(own, &param, photo_work, NULL, NULL, out, sizeof out);
        }
        if (r1 >= 0 || r2 >= 0) result = SAVE_GALLERY;
    }
    if (result == SAVE_FAILED) {
        save_last_error = r2 != -1 ? r2 : r1;
        if (have_own) result = SAVE_FILE;
    }
    save_log("%s size=%lu own=%d fromData=0x%08X fromFile=0x%08X out=%s",
             name, size, have_own, (unsigned)r1, (unsigned)r2, out);

    if (have_own) gallery_add(own);
    free(jpg);
    return result;
}
