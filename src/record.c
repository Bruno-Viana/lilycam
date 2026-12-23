#include "record.h"
#include "filter.h"
#include "save.h"
#include "fast.h"
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/rtc.h>
#include <psp2/jpegenc.h>
#include <psp2/audioin.h>

int rec_last_error = 0;

/* ---------- hardware JPEG encoder ----------
 * Its buffers must be physically contiguous, and by default it expects them in CDRAM
 * (video memory); main-memory buffers need the LPDDR2 option. One block holds the ARGB
 * input, the YCbCr420 the colour converter writes, and the JPEG output, so neither
 * side ever sees stale cache lines. Sizes allow 640x368 / 368x640: if the encoder
 * wants 16-pixel multiples it encodes the padded size and the valid region crops it. */
#define ARGB_SIZE (640 * 368 * 4)
#define YUV_SIZE (640 * 368 * 3 / 2)
#define BLOCK_SIZE (2 * 1024 * 1024)

#define IO_RING (2 * 1024 * 1024)
static uint8_t *io_ring;   /* file data waiting for the card, see "file output" */
static int rec_rot;
static int vid_w, vid_h;   /* picture size of this clip */

/* One frame takes the hardware about 35 ms, but it can work on several at once without
 * slowing down. So a few encoders take turns, each on its own thread with its own buffers:
 * three keep up with a 60 fps camera. If only some can be set up, those are used. */
#define ENC_MAX 3
typedef struct {
    SceUID block, sem, thread;
    uint32_t *argb;            /* encoder input */
    void *yuv, *out;
    SceSize out_size;
    SceJpegEncoderContext ctx;
    uint32_t *stage;           /* the camera frame, as handed over by the main thread */
    uint32_t *turned;          /* the same turned upright, when that's needed */
    int lpddr, inited, for_w, for_h, pitch;
    volatile int busy;
    volatile int in_hw;        /* inside the hardware encoder right now */
    int rot;                   /* quarter turns this frame needs */
    uint32_t ticket;           /* frames are written to the file in this order */
    uint64_t when;             /* capture time since the start of the clip, us */
} Enc;
static Enc enc[ENC_MAX];
static int enc_n;              /* how many are usable */
static int enc_ok;

static int enc_try(Enc *e, int w, int h, int fmt) {
    if (e->inited) { sceJpegEncoderEnd(e->ctx); e->inited = 0; }
    SceJpegEncoderInitParam ip;
    memset(&ip, 0, sizeof ip);
    ip.size = sizeof ip;
    ip.inWidth = w; ip.inHeight = h; ip.pixelFormat = fmt;
    ip.outBuffer = e->out; ip.outSize = e->out_size;
    ip.option = e->lpddr ? SCE_JPEGENC_INIT_PARAM_OPTION_LPDDR2_MEMORY : SCE_JPEGENC_INIT_PARAM_OPTION_NONE;
    int r = sceJpegEncoderInitWithParam(e->ctx, &ip);
    lily_log("rec: encoder %d init %dx%d fmt=%d lpddr=%d -> 0x%08X", (int)(e - enc), w, h, fmt, e->lpddr, (unsigned)r);
    if (r < 0) { rec_last_error = r; return 0; }
    e->inited = 1;
    if (w != vid_w || h != vid_h) sceJpegEncoderSetValidRegion(e->ctx, vid_w, vid_h);
    sceJpegEncoderSetHeaderMode(e->ctx, SCE_JPEGENC_HEADER_MODE_JPEG); /* full JPEG per frame: plays anywhere */
    e->pitch = w;
    return 1;
}

/* (re)initialise an encoder for vid_w x vid_h */
static int enc_setup(Enc *e) {
    if (e->inited && e->for_w == vid_w && e->for_h == vid_h) return 1;
    const int f420 = SCE_JPEGENC_PIXELFORMAT_YCBCR420 | SCE_JPEGENC_PIXELFORMAT_CSC_ARGB_YCBCR;
    int pw = (vid_w + 15) & ~15, ph = (vid_h + 15) & ~15; /* the hardware refuses anything but multiples of 16 */
    memset(e->argb, 0, ARGB_SIZE);
    memset(e->turned, 0, ARGB_SIZE);
    if (!enc_try(e, pw, ph, f420)) return 0;
    e->for_w = vid_w; e->for_h = vid_h;
    return 1;
}

static int enc_alloc(Enc *e) {
    uint8_t *mem;
    e->sem = e->thread = -1;
    e->lpddr = 0;
    e->block = sceKernelAllocMemBlock("lilyrec", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, BLOCK_SIZE, NULL);
    if (e->block < 0) {
        e->block = sceKernelAllocMemBlock("lilyrec", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, BLOCK_SIZE, NULL);
        e->lpddr = 1;
    }
    if (e->block < 0) { rec_last_error = e->block; return 0; }
    sceKernelGetMemBlockBase(e->block, (void **)&mem);
    e->argb = (uint32_t *)mem;
    e->yuv = mem + ARGB_SIZE;
    e->out = mem + ARGB_SIZE + YUV_SIZE; /* both sizes are multiples of 256 */
    e->out_size = BLOCK_SIZE - ARGB_SIZE - YUV_SIZE;
    e->ctx = memalign(256, sceJpegEncoderGetContextSize());
    e->stage = memalign(64, FW * FH * 4);
    e->turned = memalign(64, ARGB_SIZE);
    if (!e->ctx || !e->stage || !e->turned) { rec_last_error = -1; return 0; }
    return 1;
}

static void enc_free(Enc *e) {
    if (e->inited) sceJpegEncoderEnd(e->ctx);
    free(e->ctx); free(e->stage); free(e->turned);
    if (e->block > 0) sceKernelFreeMemBlock(e->block);
    memset(e, 0, sizeof *e);
    e->block = e->sem = e->thread = -1;
}

int rec_init(void) {
    if (enc_ok) return 1;
    vid_w = FW; vid_h = FH;
    if (!io_ring) io_ring = memalign(64, IO_RING);
    if (!io_ring) { rec_last_error = -1; return 0; }
    for (enc_n = 0; enc_n < ENC_MAX; enc_n++)
        if (!enc_alloc(&enc[enc_n]) || !enc_setup(&enc[enc_n])) { enc_free(&enc[enc_n]); break; }
    lily_log("rec: %d encoder(s)", enc_n);
    enc_ok = enc_n > 0;
    return enc_ok;
}

/* ---------- AVI writer ---------- */
typedef struct { uint32_t id, flags, off, size; } IdxEntry;
#define FCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define AVIIF_KEYFRAME 0x10
#define MAX_FILE 1900000000u /* stay under AVI 1.0's 2 GB */

static SceUID fd = -1;
static char path[128];
static uint32_t file_pos, movi_fcc_pos, hdr_size;
static IdxEntry *idx;
static uint32_t idx_n, idx_cap;
static uint32_t frames, audio_bytes, max_chunk, real_frames;
static int rec_fps, has_audio, active, full;
static uint64_t t0;

static uint8_t *put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; return p + 4; }
static uint8_t *put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; return p + 2; }

static int audio_rate;

/* the whole header (RIFF ... LIST movi) with the current counts; same size every time */
static uint32_t build_header(uint8_t *h, uint32_t riff_size, uint32_t movi_size) {
    uint8_t *p = h;
    uint32_t strl_v = 4 + (8 + 56) + (8 + 40), strl_a = 4 + (8 + 56) + (8 + 18);
    uint32_t hdrl = 4 + (8 + 56) + (8 + strl_v) + (has_audio ? 8 + strl_a : 0);
    p = put32(p, FCC('R','I','F','F')); p = put32(p, riff_size); p = put32(p, FCC('A','V','I',' '));
    p = put32(p, FCC('L','I','S','T')); p = put32(p, hdrl); p = put32(p, FCC('h','d','r','l'));
    /* avih */
    p = put32(p, FCC('a','v','i','h')); p = put32(p, 56);
    p = put32(p, 1000000 / rec_fps); p = put32(p, 8000000); p = put32(p, 0);
    p = put32(p, 0x10 | 0x100);                /* has index, interleaved */
    p = put32(p, frames); p = put32(p, 0); p = put32(p, has_audio ? 2 : 1);
    p = put32(p, max_chunk + 8); p = put32(p, vid_w); p = put32(p, vid_h);
    /* reserved fields: how the Vita was held, so the player can lay vertical clips across the screen */
    for (int i = 0; i < 3; i++) p = put32(p, 0);
    p = put32(p, REC_ROT_TAG | rec_rot);
    /* video stream */
    p = put32(p, FCC('L','I','S','T')); p = put32(p, strl_v); p = put32(p, FCC('s','t','r','l'));
    p = put32(p, FCC('s','t','r','h')); p = put32(p, 56);
    p = put32(p, FCC('v','i','d','s')); p = put32(p, FCC('M','J','P','G')); p = put32(p, 0);
    p = put16(p, 0); p = put16(p, 0); p = put32(p, 0);
    p = put32(p, 1); p = put32(p, rec_fps); p = put32(p, 0); p = put32(p, frames);
    p = put32(p, max_chunk); p = put32(p, 0xFFFFFFFFu); p = put32(p, 0);
    p = put16(p, 0); p = put16(p, 0); p = put16(p, vid_w); p = put16(p, vid_h);
    p = put32(p, FCC('s','t','r','f')); p = put32(p, 40);
    p = put32(p, 40); p = put32(p, vid_w); p = put32(p, vid_h); p = put16(p, 1); p = put16(p, 24);
    p = put32(p, FCC('M','J','P','G')); p = put32(p, vid_w * vid_h * 3);
    for (int i = 0; i < 4; i++) p = put32(p, 0);
    /* audio stream: 16-bit mono PCM */
    if (has_audio) {
        p = put32(p, FCC('L','I','S','T')); p = put32(p, strl_a); p = put32(p, FCC('s','t','r','l'));
        p = put32(p, FCC('s','t','r','h')); p = put32(p, 56);
        p = put32(p, FCC('a','u','d','s')); p = put32(p, 0); p = put32(p, 0);
        p = put16(p, 0); p = put16(p, 0); p = put32(p, 0);
        p = put32(p, 2); p = put32(p, audio_rate * 2); p = put32(p, 0); p = put32(p, audio_bytes / 2);
        p = put32(p, audio_rate * 2); p = put32(p, 0xFFFFFFFFu); p = put32(p, 2);
        for (int i = 0; i < 4; i++) p = put16(p, 0);
        p = put32(p, FCC('s','t','r','f')); p = put32(p, 18);
        p = put16(p, 1); p = put16(p, 1); p = put32(p, audio_rate); p = put32(p, audio_rate * 2);
        p = put16(p, 2); p = put16(p, 16); p = put16(p, 0);
    }
    p = put32(p, FCC('L','I','S','T')); p = put32(p, movi_size); p = put32(p, FCC('m','o','v','i'));
    return (uint32_t)(p - h);
}

static int idx_add(uint32_t id, uint32_t flags, uint32_t off, uint32_t size) {
    if (idx_n == idx_cap) {
        uint32_t cap = idx_cap ? idx_cap * 2 : 8192;
        IdxEntry *n = realloc(idx, cap * sizeof *n);
        if (!n) return 0;
        idx = n; idx_cap = cap;
    }
    idx[idx_n++] = (IdxEntry){id, flags, off, size};
    return 1;
}

/* ---------- file output ----------
 * A memory card write costs around 13 ms however small it is, so chunks go into a
 * ring in memory and one thread writes them out in big pieces. The encoder never
 * waits for the card unless the ring fills up. */
#define IO_MIN (128 * 1024)   /* don't bother the card with less than this... */
#define IO_MAX (512 * 1024)   /* ...or more than this at once */
static uint32_t io_head, io_tail; /* running byte counts; head: writer, tail: io thread */
static volatile int io_flush, io_quit, io_err;
static SceUID io_id = -1;
static uint32_t st_writes, st_write_us, st_wait_us;

static int io_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    for (;;) {
        uint32_t t = io_tail, n = __atomic_load_n(&io_head, __ATOMIC_ACQUIRE) - t;
        if (!n && io_quit) break;
        if (!n || (n < IO_MIN && !io_flush && !io_quit)) { sceKernelDelayThread(4000); continue; }
        uint32_t pos = t % IO_RING;
        if (n > IO_RING - pos) n = IO_RING - pos;
        if (n > IO_MAX) n = IO_MAX;
        uint64_t a = sceKernelGetProcessTimeWide();
        if (!io_err && sceIoWrite(fd, io_ring + pos, n) != (int)n) io_err = full = 1; /* card full or pulled */
        st_write_us += (uint32_t)(sceKernelGetProcessTimeWide() - a);
        st_writes++;
        __atomic_store_n(&io_tail, t + n, __ATOMIC_RELEASE);
    }
    return 0;
}

static void io_put(const void *data, uint32_t n) {
    const uint8_t *src = data;
    while (n) {
        uint32_t h = io_head, space = IO_RING - (h - __atomic_load_n(&io_tail, __ATOMIC_ACQUIRE));
        if (!space) { sceKernelDelayThread(1000); st_wait_us += 1000; continue; }
        uint32_t pos = h % IO_RING, k = n < space ? n : space;
        if (k > IO_RING - pos) k = IO_RING - pos;
        memcpy(io_ring + pos, src, k);
        __atomic_store_n(&io_head, h + k, __ATOMIC_RELEASE);
        src += k; n -= k;
    }
}

/* everything buffered so far is on the card when this returns */
static void io_drain(void) {
    io_flush = 1;
    while (__atomic_load_n(&io_tail, __ATOMIC_ACQUIRE) != io_head) sceKernelDelayThread(1000);
    io_flush = 0;
}

/* one chunk: header, data, pad byte to keep RIFF word alignment */
static void write_chunk(uint32_t id, const void *data, uint32_t size, uint32_t flags) {
    uint8_t h[8], pad = 0;
    put32(h, id); put32(h + 4, size);
    if (full) return;
    if (!idx_add(id, flags, file_pos - movi_fcc_pos, size)) { full = 1; return; }
    io_put(h, 8);
    if (size) io_put(data, size);
    if (size & 1) io_put(&pad, 1);
    file_pos += 8 + size + (size & 1);
    if (size > max_chunk) max_chunk = size;
    if (file_pos > MAX_FILE) full = 1;
}

/* ---------- microphone ---------- */
#define RING (48000 * 2) /* samples: 2 s at 48 kHz */
static int16_t ring[RING];
static volatile uint32_t ring_head, ring_tail; /* head: mic thread, tail: writer */
static int mic_port = -1, mic_grain;
static volatile int mic_quit;
static int mic_muted, mic_peak, mic_errors;
static SceUID mic_thread_id = -1;
static int16_t drain_buf[RING];

static int mic_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    static int16_t buf[1024];
    while (!mic_quit) {
        if (sceAudioInInput(mic_port, buf) < 0) { mic_errors++; sceKernelDelayThread(2000); continue; }
        uint32_t h = ring_head;
        if (h - ring_tail + mic_grain > RING) continue; /* writer stalled: drop */
        for (int i = 0; i < mic_grain; i++) {
            ring[(h + i) % RING] = buf[i];
            if (abs(buf[i]) > mic_peak) mic_peak = abs(buf[i]);
        }
        ring_head = h + mic_grain;
    }
    return 0;
}

/* listens for up to 0.3 s; a working mic is never exactly silent. Returns the peak. */
static int mic_listen(int port, int grain, int rate) {
    static int16_t buf[1024];
    int peak = 0;
    for (int got = 0; got < rate * 3 / 10 && peak < 2; got += grain) {
        int r = sceAudioInInput(port, buf);
        if (r < 0) { lily_log("rec: mic input -> 0x%08X", (unsigned)r); break; }
        for (int i = 0; i < grain; i++) if (abs(buf[i]) > peak) peak = abs(buf[i]);
    }
    return peak;
}

static int mic_open(void) {
    static const struct { int type, grain, rate; } tries[] = {
        {SCE_AUDIO_IN_PORT_TYPE_RAW, 768, 48000}, {SCE_AUDIO_IN_PORT_TYPE_VOICE, 512, 16000}, {SCE_AUDIO_IN_PORT_TYPE_RAW, 256, 16000},
    };
    enum { N = sizeof tries / sizeof *tries };
    static int good = -1; /* the setup that was heard working */
    mic_muted = sceAudioInGetStatus(SCE_AUDIO_IN_GETSTATUS_MUTE) == 1;
    if (mic_muted) lily_log("rec: microphone is muted in the Vita's settings");
    /* last pass: nothing was heard, record with whatever opens */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < N; i++) {
            if (!pass && good >= 0 && i != good) continue;
            int p = sceAudioInOpenPort(tries[i].type, tries[i].grain, tries[i].rate, SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO);
            if (p < 0) { lily_log("rec: mic open type=%d %dHz -> 0x%08X", tries[i].type, tries[i].rate, (unsigned)p); continue; }
            if (!pass && good < 0 && !mic_muted) {
                int peak = mic_listen(p, tries[i].grain, tries[i].rate);
                lily_log("rec: mic type=%d %dHz peak=%d adopted=%d", tries[i].type, tries[i].rate, peak, sceAudioInGetAdopt(tries[i].type));
                if (!peak) { sceAudioInReleasePort(p); continue; }
                good = i;
            }
            mic_port = p; mic_grain = tries[i].grain; audio_rate = tries[i].rate;
            return 1;
        }
    return 0;
}

static void mic_close(void) {
    if (mic_thread_id >= 0) {
        mic_quit = 1;
        sceKernelWaitThreadEnd(mic_thread_id, NULL, NULL);
        sceKernelDeleteThread(mic_thread_id);
        mic_thread_id = -1;
    }
    if (mic_port >= 0) { sceAudioInReleasePort(mic_port); mic_port = -1; }
}

/* writes whatever the mic has captured since the last call as one chunk */
static void drain_audio(void) {
    if (!has_audio) return;
    uint32_t h = ring_head, t = ring_tail, n = h - t;
    if (!n) return;
    for (uint32_t i = 0; i < n; i++) drain_buf[i] = ring[(t + i) % RING];
    ring_tail = h;
    write_chunk(FCC('0','1','w','b'), drain_buf, n * 2, AVIIF_KEYFRAME);
    audio_bytes += n * 2;
}

/* ---------- encoder threads ---------- */
static volatile int enc_quit;
static uint32_t next_ticket;           /* main thread: number of the next frame handed over */
static volatile uint32_t turn;         /* the frame whose turn it is to be written */

/* empty video chunks = "repeat the previous frame": keeps the video on the clock */
static void fill_to(uint32_t target) {
    while (frames < target && !full) { write_chunk(FCC('0','0','d','c'), NULL, 0, 0); frames++; }
}

/* where pixel (x, y) of the picture turned rot x 90° clockwise comes from in the camera frame */
static inline int turned(int rot, int x, int y) {
    switch (rot) {
        case 1:  return (FH - 1 - x) * FW + y;
        case 2:  return (FH - 1 - y) * FW + FW - 1 - x;
        case 3:  return x * FW + FW - 1 - y;
        default: return y * FW + x;
    }
}

/* camera frame (640x360) -> encoder input, turned e->rot quarters: in 8x8 tiles so reads
 * and writes stay in cache lines */
static void place_frame(Enc *e) {
    const uint32_t *stage = e->stage;
    uint32_t *d = e->turned;
    const int pitch = e->pitch, rot = e->rot;
    if (!rot && pitch == FW) { fast_copy(e->argb, stage, FW * FH * 4); return; } /* nothing to turn */
#ifdef __ARM_NEON
    if (rot == 2) { /* upside down: the whole picture backwards */
        const uint32_t *s = stage + FW * FH;
        for (int y = 0; y < FH; y++) {
            uint32_t *o = d + y * pitch;
            for (int x = 0; x < FW; x += 8) {
                s -= 8;
                __builtin_prefetch(s - 64);
                __builtin_prefetch(o + x + 64, 1);
                uint32x4_t a = vrev64q_u32(vld1q_u32(s + 4)), b = vrev64q_u32(vld1q_u32(s));
                vst1q_u32(o + x, vcombine_u32(vget_high_u32(a), vget_low_u32(a)));
                vst1q_u32(o + x + 4, vcombine_u32(vget_high_u32(b), vget_low_u32(b)));
            }
        }
        fast_copy(e->argb, d, pitch * vid_h * 4);
        return;
    }
#endif
    const int step = turned(rot, 1, 0) - turned(rot, 0, 0);
    for (int by = 0; by < vid_h; by += 8)
        for (int bx = 0; bx < vid_w; bx += 8)
            for (int y = by; y < by + 8 && y < vid_h; y++) {
                uint32_t *o = d + y * pitch;
                const uint32_t *s = stage + turned(rot, bx, y);
                for (int x = bx; x < bx + 8 && x < vid_w; x++, s += step) o[x] = *s;
            }
    fast_copy(e->argb, d, pitch * vid_h * 4);
}

static char poster[128];
static int poster_done;
static uint32_t st_both_n, st_both_us; /* encodes that overlapped with the other encoder */
static uint32_t st_turned; /* frames that had to be turned */
static uint32_t st_offered, st_place_us, st_csc_us, st_enc_us, st_enc_n; /* where recording time goes, for the log */

/* the part of a frame that has to happen in order; n = JPEG size or error */
static void write_frame(Enc *e, int n) {
    drain_audio();
    if (n <= 0) { rec_last_error = n; return; }
    if (!poster_done) { /* first frame doubles as the gallery poster */
        SceUID pf = sceIoOpen(poster, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (pf >= 0) { sceIoWrite(pf, e->out, n); sceIoClose(pf); }
        poster_done = 1;
    }
    /* write it unless its time slot is already filled; up to one slot early is fine
     * (camera and CPU clocks jitter), so frames aren't dropped needlessly */
    uint32_t slot = (uint32_t)(e->when * rec_fps / 1000000u);
    if (slot + 1 < frames) return;
    fill_to(slot);
    write_chunk(FCC('0','0','d','c'), e->out, (uint32_t)n, AVIIF_KEYFRAME);
    frames++;
    real_frames++;
}

static int others_in_hw(const Enc *e) {
    for (int i = 0; i < ENC_MAX; i++) if (&enc[i] != e && enc[i].in_hw) return 1;
    return 0;
}

static int enc_thread(SceSize args, void *argp) {
    (void)args;
    Enc *e = &enc[*(int *)argp];
    for (;;) {
        sceKernelWaitSema(e->sem, 1, NULL);
        if (enc_quit) break;
        uint64_t a = sceKernelGetProcessTimeWide();
        place_frame(e);
        uint64_t b = sceKernelGetProcessTimeWide();
        int c = sceJpegEncoderCsc(e->ctx, e->yuv, e->argb, e->pitch, SCE_JPEGENC_PIXELFORMAT_ARGB8888);
        uint64_t d = sceKernelGetProcessTimeWide();
        e->in_hw = 1;
        int both = others_in_hw(e);
        int n = sceJpegEncoderEncode(e->ctx, e->yuv);
        both |= others_in_hw(e);
        e->in_hw = 0;
        uint64_t f = sceKernelGetProcessTimeWide();
        if (c < 0 && n <= 0) n = c;
        while (turn != e->ticket) sceKernelDelayThread(300);
        /* one thread at a time from here to turn++ */
        st_place_us += (uint32_t)(b - a);
        st_csc_us += (uint32_t)(d - b);
        st_enc_us += (uint32_t)(f - d);
        st_enc_n++;
        if (e->rot) st_turned++;
        if (both) { st_both_n++; st_both_us += (uint32_t)(f - d); }
        if (e->ticket < 2 || (n <= 0 && rec_last_error != n)) /* first frames + new errors */
            lily_log("rec: encoder %d csc=0x%08X encode=0x%08X", (int)(e - enc), (unsigned)c, (unsigned)n);
        if (n <= 0 && e != enc && enc_n > e - enc) enc_n = (int)(e - enc); /* an extra encoder doesn't work out: carry on with those before it */
        write_frame(e, n);
        __sync_synchronize();
        turn++;
        e->busy = 0;
    }
    return 0;
}

/* ---------- public ---------- */
int rec_start(int fps, int rot) {
    if (active || !rec_init()) return 0;
    rec_last_error = 0;
    rec_rot = rot & 3;
    vid_w = rec_rot & 1 ? FH : FW;
    vid_h = rec_rot & 1 ? FW : FH;
    if (!enc_setup(&enc[0])) return 0;
    for (int i = 1; i < enc_n; i++) if (!enc_setup(&enc[i])) enc_n = i;
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/lilycam", 0777);
    sceIoMkdir(REC_DIR, 0777);
    SceDateTime t;
    sceRtcGetCurrentClockLocalTime(&t);
    snprintf(path, sizeof path, REC_DIR "/LILY_%04d%02d%02d_%02d%02d%02d.avi", t.year, t.month, t.day, t.hour, t.minute, t.second);
    fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) { rec_last_error = fd; return 0; }
    snprintf(poster, sizeof poster, "%s", path);
    strcpy(strrchr(poster, '.'), ".jpg");
    poster_done = 0;

    rec_fps = fps > 0 ? fps : 30;
    frames = audio_bytes = max_chunk = idx_n = real_frames = 0;
    full = io_err = 0;
    next_ticket = turn = 0;
    st_turned = st_both_n = st_both_us = st_offered = st_csc_us = st_place_us = st_enc_us = st_enc_n = st_writes = st_write_us = st_wait_us = 0;
    ring_head = ring_tail = 0;
    mic_peak = mic_errors = 0;
    has_audio = mic_open();

    uint8_t h[512];
    hdr_size = build_header(h, 0, 0);
    io_put(h, hdr_size);
    file_pos = hdr_size;
    movi_fcc_pos = hdr_size - 4;

    enc_quit = 0;
    for (int i = 0; i < enc_n; i++) {
        if (enc[i].thread >= 0) continue;
        enc[i].sem = sceKernelCreateSema("recjob", 0, 0, 1, NULL);
        /* above the camera filter: a filter frame late is invisible, a dropped video frame isn't */
        enc[i].thread = sceKernelCreateThread("recenc", enc_thread, 0x10000100 - 5, 0x4000, 0, 0, NULL);
        if (enc[i].thread < 0) { /* no thread: use the ones before it, if any */
            rec_last_error = enc[i].thread;
            enc_n = i;
            if (!i) { enc_ok = 0; sceIoClose(fd); fd = -1; return 0; }
            break;
        }
        sceKernelStartThread(enc[i].thread, sizeof i, &i);
    }
    if (io_id < 0) {
        io_quit = 0;
        io_id = sceKernelCreateThread("recio", io_thread, 0x10000100 - 8, 0x4000, 0, 0, NULL);
        if (io_id < 0) { rec_last_error = io_id; sceIoClose(fd); fd = -1; return 0; }
        sceKernelStartThread(io_id, 0, NULL);
    }
    t0 = sceKernelGetProcessTimeWide();
    if (has_audio) {
        mic_quit = 0;
        mic_thread_id = sceKernelCreateThread("recmic", mic_thread, 0x10000100 - 10, 0x4000, 0, 0, NULL);
        if (mic_thread_id >= 0) sceKernelStartThread(mic_thread_id, 0, NULL);
    }
    active = 1;
    return 1;
}

uint32_t *rec_frame(uint32_t *frame, int rot) {
    if (!active) return frame;
    st_offered++;
    if (full) return frame;
    for (int i = 0; i < enc_n; i++) {
        Enc *e = &enc[i];
        if (e->busy) continue;
        uint32_t *spare = e->stage;
        e->stage = frame; /* swapped, not copied */
        /* Held the way the clip was started, or upside down to that: turned upright. Held the
         * other way (tall in a wide clip or the reverse): left lying on its side, full size. */
        e->rot = !((rot ^ rec_rot) & 1) ? rot & 3 : rec_rot & 1 ? rec_rot : 0;
        e->when = sceKernelGetProcessTimeWide() - t0;
        e->ticket = next_ticket++;
        e->busy = 1;
        sceKernelSignalSema(e->sem, 1);
        return spare;
    }
    return frame; /* all encoders busy: this one isn't recorded */
}

int rec_stop(void) {
    if (!active) return 0;
    active = 0;
    for (int i = 0; i < ENC_MAX; i++) while (enc[i].busy) sceKernelDelayThread(1000); /* let the last frames finish */
    mic_close();
    drain_audio();
    fill_to((uint32_t)((sceKernelGetProcessTimeWide() - t0) * rec_fps / 1000000u));

    uint64_t wall = sceKernelGetProcessTimeWide() - t0;
    io_drain(); /* the rest goes straight to the file */

    /* idx1, then the header again with the final counts */
    uint32_t movi_size = file_pos - (movi_fcc_pos - 4);
    uint8_t h[512];
    put32(h, FCC('i','d','x','1')); put32(h + 4, idx_n * sizeof(IdxEntry));
    sceIoWrite(fd, h, 8);
    if (idx_n) sceIoWrite(fd, idx, idx_n * sizeof(IdxEntry));
    file_pos += 8 + idx_n * sizeof(IdxEntry);
    build_header(h, file_pos - 8, movi_size);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    int ok = sceIoWrite(fd, h, hdr_size) == (int)hdr_size;
    sceIoClose(fd);
    fd = -1;
    free(idx); idx = NULL; idx_n = idx_cap = 0;
    lily_log("rec: %s %dx%d %dfps frames=%u encoded=%u audio=%u bytes mic=%d %dHz peak=%d errors=%d%s",
             path, vid_w, vid_h, rec_fps, (unsigned)frames, (unsigned)real_frames, (unsigned)audio_bytes,
             has_audio, audio_rate, mic_peak, mic_errors, real_frames ? "" : " (no picture: removed)");
    if (st_enc_n && wall)
        lily_log("rec: camera %u fps, recorded %u fps; per frame: copy %u us, colour %u us, encode %u us; card: %u writes, %u us each; waited %u ms",
                 (unsigned)(st_offered * 1000000ull / wall), (unsigned)(real_frames * 1000000ull / wall),
                 (unsigned)(st_place_us / st_enc_n), (unsigned)(st_csc_us / st_enc_n), (unsigned)(st_enc_us / st_enc_n),
                 (unsigned)st_writes, st_writes ? (unsigned)(st_write_us / st_writes) : 0, (unsigned)(st_wait_us / 1000));
    if (st_enc_n)
        lily_log("rec: encodes overlapping %u, %u us each; alone %u, %u us each; turned %u; not recorded %u of %u", (unsigned)st_both_n, st_both_n ? (unsigned)(st_both_us / st_both_n) : 0,
                 (unsigned)(st_enc_n - st_both_n), st_enc_n > st_both_n ? (unsigned)((st_enc_us - st_both_us) / (st_enc_n - st_both_n)) : 0, (unsigned)st_turned, (unsigned)(st_offered - real_frames), (unsigned)st_offered);
    if (!real_frames) { sceIoRemove(path); sceIoRemove(poster); return 0; }
    return ok;
}

int rec_active(void) { return active; }
int rec_full(void) { return full; }
int rec_has_audio(void) { return has_audio; }
int rec_mic_muted(void) { return mic_muted; }
const char *rec_path(void) { return path; }
uint64_t rec_elapsed_us(void) { return active ? sceKernelGetProcessTimeWide() - t0 : 0; }

void rec_quit(void) {
    rec_stop();
    enc_quit = 1;
    for (int i = 0; i < ENC_MAX; i++)
        if (enc_ok && enc[i].block > 0 && enc[i].thread >= 0) {
            sceKernelSignalSema(enc[i].sem, 1);
            sceKernelWaitThreadEnd(enc[i].thread, NULL, NULL);
            sceKernelDeleteThread(enc[i].thread);
            sceKernelDeleteSema(enc[i].sem);
        }
    if (io_id >= 0) {
        io_quit = 1;
        sceKernelWaitThreadEnd(io_id, NULL, NULL);
        sceKernelDeleteThread(io_id);
        io_id = -1;
    }
    if (enc_ok) for (int i = 0; i < ENC_MAX; i++) if (enc[i].block > 0) enc_free(&enc[i]);
    enc_ok = 0;
    free(io_ring); io_ring = NULL;
}
