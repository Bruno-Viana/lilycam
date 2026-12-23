#include "player.h"
#include "record.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <jpeglib.h>
#ifdef PLAYER_HOST_TEST
#include "vita_stub.h"
#define lily_log(...) (printf(__VA_ARGS__), printf("\n"))
#else
#include <math.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <vita2d.h>
#include "ui.h"
#include "save.h"
#endif

#define NSLOT 6   /* decoded frames in flight */
#define NDEC 3    /* decoder threads */
#define AGRAIN 512

typedef struct { uint32_t frame_no, off, size; } VFrame;      /* a real (non-empty) video frame */
typedef struct { uint32_t off, size; uint64_t first; } AChunk; /* first = index of its first sample */

static char err[128];
static char path[128];
static int active;
static int vw, vh, fps, arate, achan = 1;
static int vrot; /* quarter turns the pictures were given when the clip was recorded */
static uint32_t us_per_frame, total_frames;
static VFrame *vf;
static int nreal;
static AChunk *ac;
static int nac;
static uint32_t max_vsize, max_asize;

/* decoded-frame slots: state 0 free, 1 decoding, 2 ready */
static uint8_t *slot_buf[NSLOT];
static int slot_k[NSLOT], slot_state[NSLOT], slot_gen[NSLOT];
static volatile int next_k, want_k, shown_k, gen, quit;
static SceUID mtx = -1;
static SceUID dec_th[NDEC], aud_th = -1;
static int n_dec_threads;
static volatile int decoded, decode_ms_x10;

/* audio */
static volatile int playing, agen;
static volatile uint64_t aseek_sample;

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static int is(const uint8_t *p, const char *f) { return memcmp(p, f, 4) == 0; }
static void lock(void) { sceKernelLockMutex(mtx, 1, NULL); }
static void unlock(void) { sceKernelUnlockMutex(mtx, 1); }

const char *player_error(void) { return err; }
int player_active(void) { return active; }

/* ---------- reading the AVI ---------- */
static int add_entry(const uint8_t *id, uint32_t data_off, uint32_t size, uint64_t *samples) {
    if (id[2] == 'd' && (id[3] == 'c' || id[3] == 'b') && id[0] == '0' && id[1] == '0') {
        if (size) {
            VFrame *n = (nreal & 1023) ? vf : realloc(vf, (nreal + 1024) * sizeof *vf);
            if (!n) return 0;
            vf = n;
            vf[nreal++] = (VFrame){total_frames, data_off, size};
            if (size > max_vsize) max_vsize = size;
        }
        total_frames++;
    } else if (id[2] == 'w' && id[3] == 'b' && id[0] == '0' && id[1] == '1' && size) {
        AChunk *n = (nac & 1023) ? ac : realloc(ac, (nac + 1024) * sizeof *ac);
        if (!n) return 0;
        ac = n;
        ac[nac++] = (AChunk){data_off, size, *samples};
        *samples += size / 2 / achan;
        if (size > max_asize) max_asize = size;
    }
    return 1;
}

static int parse(void) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) { snprintf(err, sizeof err, "can't open the file (0x%08X)", (unsigned)fd); return 0; }
    uint32_t fsize = (uint32_t)sceIoLseek(fd, 0, SCE_SEEK_END);
    uint32_t hn = fsize < 16384 ? fsize : 16384;
    uint8_t *h = malloc(hn);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    if (!h || sceIoRead(fd, h, hn) != (int)hn || hn < 64 || !is(h, "RIFF") || !is(h + 8, "AVI ")) {
        free(h); sceIoClose(fd);
        snprintf(err, sizeof err, "not a video lily cam can play");
        return 0;
    }
    int has_vids = 0, has_auds = 0, bits = 16;
    uint32_t movi = 0;
    for (uint32_t i = 12; i + 64 <= hn; i++) {
        if (is(h + i, "avih")) { us_per_frame = rd32(h + i + 8);
            uint32_t tag = rd32(h + i + 8 + 52);
            vrot = (tag & ~3u) == REC_ROT_TAG ? (int)(tag & 3) : 0;
        }
        else if (is(h + i, "strh")) {
            int vids = is(h + i + 8, "vids"), auds = is(h + i + 8, "auds");
            for (uint32_t j = i + 8; j + 32 <= hn; j++)
                if (is(h + j, "strf")) {
                    const uint8_t *f = h + j + 8;
                    if (vids && !has_vids) { vw = (int)rd32(f + 4); vh = abs((int)rd32(f + 8)); has_vids = 1; }
                    if (auds && !has_auds) { achan = rd16(f + 2); arate = (int)rd32(f + 4); bits = rd16(f + 14); has_auds = 1; }
                    break;
                }
        } else if (is(h + i, "movi") && i >= 8 && is(h + i - 8, "LIST")) { movi = i; break; }
    }
    free(h);
    if (!has_vids || !movi || !us_per_frame || vw <= 0 || vh <= 0 || vw > 1920 || vh > 1920) {
        sceIoClose(fd);
        snprintf(err, sizeof err, "not a video lily cam can play");
        return 0;
    }
    if (!has_auds || bits != 16 || achan < 1 || achan > 2) arate = 0;
    fps = (int)((1000000u + us_per_frame / 2) / us_per_frame);

    /* the movi list size is 0 if recording never finished: then everything to EOF */
    uint8_t b[8];
    sceIoLseek(fd, movi - 4, SCE_SEEK_SET);
    sceIoRead(fd, b, 4);
    uint32_t movi_size = rd32(b), end = movi_size ? movi + movi_size : fsize;
    if (end > fsize) end = fsize;
    uint64_t samples = 0;
    int used_index = 0;

    /* idx1 right after movi: one read instead of walking every chunk */
    sceIoLseek(fd, end + (end & 1), SCE_SEEK_SET);
    if (movi_size && sceIoRead(fd, b, 8) == 8 && is(b, "idx1")) {
        uint32_t n = rd32(b + 4) / 16;
        uint8_t *idx = n ? malloc(n * 16) : NULL;
        if (idx && sceIoRead(fd, idx, n * 16) == (int)(n * 16)) {
            /* offsets are relative to the 'movi' fourcc (or, in some files, absolute) */
            uint32_t base = movi;
            uint8_t c[4];
            sceIoLseek(fd, base + rd32(idx + 8), SCE_SEEK_SET);
            if (sceIoRead(fd, c, 4) != 4 || memcmp(c, idx, 4)) base = 0;
            used_index = 1;
            for (uint32_t k = 0; k < n; k++)
                if (!add_entry(idx + k * 16, base + rd32(idx + k * 16 + 8) + 8, rd32(idx + k * 16 + 12), &samples)) break;
        }
        free(idx);
    }
    if (!used_index) { /* no index (recording cut short): walk the chunks */
        uint32_t pos = movi + 4;
        while (pos + 8 <= end) {
            sceIoLseek(fd, pos, SCE_SEEK_SET);
            if (sceIoRead(fd, b, 8) != 8) break;
            uint32_t size = rd32(b + 4);
            if (is(b, "LIST")) { pos += 12; continue; }
            if (pos + 8 + size > end) break;
            if (!add_entry(b, pos + 8, size, &samples)) break;
            pos += 8 + size + (size & 1);
        }
    }
    sceIoClose(fd);
    if (!nreal) {
        snprintf(err, sizeof err, "this clip has no picture (recorded by an older lily cam)");
        return 0;
    }
    if (!nac) arate = 0;
    return 1;
}

/* ---------- read-ahead cache ----------
 * At 60 fps a clip is well over 100 small chunks a second, and small card reads are
 * slow. All threads read through a few big blocks instead; the decoders run ahead of
 * the clock, so the sound normally finds its block already loaded. */
#define NBLK 8
#define BLK (256 * 1024)
static uint8_t *blk_mem;
static int blk_no[NBLK], blk_len[NBLK], blk_state[NBLK], blk_pins[NBLK]; /* state 0 empty, 1 loading, 2 ready */
static uint32_t blk_used[NBLK], blk_clock;
static volatile int card_reads, card_us;

static int read_at(SceUID fd, uint32_t off, void *dst, uint32_t n) {
    uint8_t *d = dst;
    while (n && !quit) {
        int no = off / BLK, b = -1, load = 0;
        lock();
        for (int i = 0; i < NBLK; i++) if (blk_state[i] && blk_no[i] == no) b = i;
        if (b < 0) { /* take the least recently used block nobody is reading */
            for (int i = 0; i < NBLK; i++)
                if (blk_state[i] != 1 && !blk_pins[i] && (b < 0 || blk_used[i] < blk_used[b])) b = i;
            if (b >= 0) { blk_no[b] = no; blk_state[b] = 1; load = 1; }
        }
        int ready = b >= 0 && blk_state[b] == 2;
        if (ready) blk_pins[b]++;
        if (b >= 0) blk_used[b] = ++blk_clock;
        unlock();
        if (load) {
            uint64_t a = sceKernelGetProcessTimeWide();
            sceIoLseek(fd, (long long)no * BLK, SCE_SEEK_SET);
            int got = sceIoRead(fd, blk_mem + b * BLK, BLK);
            lock();
            blk_len[b] = got;
            blk_state[b] = got > 0 ? 2 : 0;
            card_reads++;
            card_us += (int)(sceKernelGetProcessTimeWide() - a);
            unlock();
            if (got <= 0) return 0;
            continue;
        }
        if (!ready) { sceKernelDelayThread(1000); continue; }
        uint32_t in = off % BLK, k = 0;
        if ((int)in < blk_len[b]) {
            k = blk_len[b] - in;
            if (k > n) k = n;
            memcpy(d, blk_mem + b * BLK + in, k);
        }
        lock();
        blk_pins[b]--;
        unlock();
        if (!k) return 0; /* past the end of the file */
        d += k; off += k; n -= k;
    }
    return n == 0;
}

/* ---------- decoding ---------- */
typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
} JErr;
static void jerr_exit(j_common_ptr c) { longjmp(((JErr *)c->err)->jb, 1); }
static void jerr_quiet(j_common_ptr c, int lvl) { (void)c; (void)lvl; }

/* one JPEG into dst (vw x vh RGBA). Its own function so the setjmp error path
 * can't clobber the caller's locals. */
static int decode_jpeg(struct jpeg_decompress_struct *ci, JErr *je, const uint8_t *buf, uint32_t size, uint8_t *dst) {
    JSAMPROW rows[16];
    if (setjmp(je->jb)) { jpeg_abort_decompress(ci); return 0; }
    jpeg_mem_src(ci, buf, size);
    jpeg_read_header(ci, TRUE);
    ci->out_color_space = JCS_EXT_RGBA;
    ci->dct_method = JDCT_IFAST;
    ci->do_fancy_upsampling = FALSE;
    ci->do_block_smoothing = FALSE;
    jpeg_start_decompress(ci);
    if ((int)ci->output_width != vw || (int)ci->output_height != vh) { jpeg_abort_decompress(ci); return 0; }
    while (ci->output_scanline < ci->output_height) {
        int n = ci->output_height - ci->output_scanline;
        if (n > 16) n = 16;
        for (int r = 0; r < n; r++) rows[r] = dst + (ci->output_scanline + r) * vw * 4;
        jpeg_read_scanlines(ci, rows, n);
    }
    jpeg_finish_decompress(ci);
    return 1;
}

static int dec_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    uint8_t *buf = malloc(max_vsize);
    struct jpeg_decompress_struct ci;
    JErr je;
    ci.err = jpeg_std_error(&je.pub);
    je.pub.error_exit = jerr_exit;
    je.pub.emit_message = jerr_quiet;
    jpeg_create_decompress(&ci);
    if (fd < 0 || !buf) quit = 1;

    while (!quit) {
        int s = -1, k = 0, g = 0;
        lock();
        if (next_k < want_k) next_k = want_k;
        if (next_k < nreal && next_k <= shown_k + NSLOT - 1)
            for (int i = 0; i < NSLOT; i++) if (!slot_state[i]) { s = i; break; }
        if (s >= 0) { k = next_k++; slot_state[s] = 1; slot_k[s] = k; slot_gen[s] = g = gen; }
        unlock();
        if (s < 0) { sceKernelDelayThread(2000); continue; }

        uint64_t t0 = sceKernelGetProcessTimeWide();
        int ok = 0;
        if (read_at(fd, vf[k].off, buf, vf[k].size)) t0 = sceKernelGetProcessTimeWide(), ok = decode_jpeg(&ci, &je, buf, vf[k].size, slot_buf[s]);
        int ms10 = (int)((sceKernelGetProcessTimeWide() - t0) / 100);
        lock();
        slot_state[s] = ok && slot_gen[s] == gen ? 2 : 0;
        if (ok) { decoded++; decode_ms_x10 += ms10; }
        unlock();
    }
    jpeg_destroy_decompress(&ci);
    free(buf);
    if (fd >= 0) sceIoClose(fd);
    return 0;
}

static int frame_for(uint64_t pos_us) {
    uint32_t f = (uint32_t)(pos_us / us_per_frame);
    int lo = 0, hi = nreal - 1, best = -1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (vf[m].frame_no <= f) { best = m; lo = m + 1; } else hi = m - 1;
    }
    return best;
}

static int shown_slot = -1;

const uint8_t *player_core_tick(uint64_t pos_us) {
    if (!active) return NULL;
    int need = frame_for(pos_us);
    if (need < 0) return NULL;
    int best = -1, bs = -1;
    lock();
    want_k = need;
    for (int i = 0; i < NSLOT; i++)
        if (slot_state[i] == 2 && slot_k[i] <= need && slot_k[i] > shown_k && slot_k[i] > best) { best = slot_k[i]; bs = i; }
    if (bs >= 0) {
        shown_k = best;
        shown_slot = bs;
        for (int i = 0; i < NSLOT; i++) if (slot_state[i] == 2 && slot_k[i] < shown_k) slot_state[i] = 0;
    }
    unlock();
    return bs >= 0 ? slot_buf[bs] : NULL;
}

/* drop everything decoded and restart from pos */
static void core_seek(uint64_t pos_us) {
    int k = frame_for(pos_us);
    if (k < 0) k = 0;
    lock();
    gen++;
    for (int i = 0; i < NSLOT; i++) if (slot_state[i] == 2) slot_state[i] = 0;
    shown_k = k - 1;
    next_k = want_k = k;
    unlock();
}

int player_core_shown_frame(void) { return shown_k >= 0 && shown_k < nreal ? (int)vf[shown_k].frame_no : -1; }

void player_core_info(int *w, int *h, int *f, uint64_t *duration_us, int *real_frames) {
    if (w) *w = vw;
    if (h) *h = vh;
    if (f) *f = fps;
    if (duration_us) *duration_us = (uint64_t)total_frames * us_per_frame;
    if (real_frames) *real_frames = nreal;
}

/* ---------- sound ---------- */
static int aud_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, AGRAIN, arate, achan == 2 ? SCE_AUDIO_OUT_MODE_STEREO : SCE_AUDIO_OUT_MODE_MONO);
    if (port < 0) { lily_log("play: audio port %d Hz -> 0x%08X", arate, (unsigned)port); return 0; }
    int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    int16_t *chunk = malloc(max_asize + 2), out[AGRAIN * 2];
    int my_gen = -1, ci = 0, have = 0, out_err = 0, out_peak = 0;
    uint32_t avail = 0, at = 0; /* samples (per channel) in chunk / read position */
    while (!quit && fd >= 0 && chunk) {
        if (!playing) { sceKernelDelayThread(4000); continue; }
        if (my_gen != agen) {
            my_gen = agen;
            uint64_t s = aseek_sample;
            int lo = 0, hi = nac - 1;
            ci = 0;
            while (lo <= hi) { int m = (lo + hi) / 2; if (ac[m].first <= s) { ci = m; lo = m + 1; } else hi = m - 1; }
            have = 0;
            at = (uint32_t)(s - ac[ci].first);
        }
        int n = AGRAIN * achan;
        for (int i = 0; i < n; ) {
            if (!have) {
                if (ci >= nac) { memset(out + i, 0, (n - i) * 2); break; }
                have = read_at(fd, ac[ci].off, chunk, ac[ci].size);
                avail = ac[ci].size / 2 / achan;
                if (!have) { ci++; at = 0; continue; }
            }
            if (at >= avail) { ci++; at = 0; have = 0; continue; }
            uint32_t take = (avail - at) * achan;
            if (take > (uint32_t)(n - i)) take = n - i;
            memcpy(out + i, chunk + at * achan, take * 2);
            i += take;
            at += take / achan;
        }
        int r = sceAudioOutOutput(port, out); /* blocks for one grain: paces the thread */
        if (r < 0 && !out_err) { out_err = r; lily_log("play: audio output -> 0x%08X", (unsigned)r); }
        for (int i = 0; i < n; i++) if (abs(out[i]) > out_peak) out_peak = abs(out[i]);
    }
    sceAudioOutOutput(port, NULL);
    lily_log("play: sound peak=%d%s", out_peak, out_peak ? "" : " (silent clip)");
    sceAudioOutReleasePort(port);
    free(chunk);
    if (fd >= 0) sceIoClose(fd);
    return 0;
}

/* ---------- open / close ---------- */
static uint64_t pos_base, t_play, play_wall, shown_frames;
static int ended;

int player_open(const char *p) {
    player_close();
    err[0] = 0;
    snprintf(path, sizeof path, "%s", p);
    vf = NULL; ac = NULL; nreal = nac = 0; total_frames = 0; max_vsize = max_asize = 0;
    vw = vh = fps = arate = 0; achan = 1; us_per_frame = 0; vrot = 0;
    if (!parse()) { lily_log("play: %s: %s", path, err); free(vf); free(ac); vf = NULL; ac = NULL; return 0; }
    for (int i = 0; i < NSLOT; i++) {
        slot_buf[i] = malloc((size_t)vw * vh * 4);
        slot_state[i] = 0;
        if (!slot_buf[i]) {
            for (int j = 0; j < i; j++) { free(slot_buf[j]); slot_buf[j] = NULL; }
            free(vf); free(ac); vf = NULL; ac = NULL;
            snprintf(err, sizeof err, "not enough memory to play this");
            return 0;
        }
    }
    blk_mem = malloc(NBLK * BLK);
    if (!blk_mem) {
        for (int i = 0; i < NSLOT; i++) { free(slot_buf[i]); slot_buf[i] = NULL; }
        free(vf); free(ac); vf = NULL; ac = NULL;
        snprintf(err, sizeof err, "not enough memory to play this");
        return 0;
    }
    memset(blk_state, 0, sizeof blk_state);
    memset(blk_pins, 0, sizeof blk_pins);
    memset(blk_used, 0, sizeof blk_used);
    blk_clock = 0; card_reads = card_us = 0;
    mtx = sceKernelCreateMutex("lilyplay", 0, 0, NULL);
    quit = 0; gen = 0; next_k = want_k = 0; shown_k = -1; shown_slot = -1;
    decoded = decode_ms_x10 = 0;
    playing = 0; agen = 0; aseek_sample = 0;
    pos_base = 0; ended = 0; play_wall = shown_frames = 0;
    active = 1;
    n_dec_threads = 0;
    for (int i = 0; i < NDEC; i++) {
        dec_th[i] = sceKernelCreateThread("lilydec", dec_thread, 0x10000100 + 1, 0x10000, 0, 0, NULL);
        if (dec_th[i] >= 0) { sceKernelStartThread(dec_th[i], 0, NULL); n_dec_threads++; }
    }
    if (arate) {
        aud_th = sceKernelCreateThread("lilyaud", aud_thread, 0x10000100 - 10, 0x4000, 0, 0, NULL);
        if (aud_th >= 0) sceKernelStartThread(aud_th, 0, NULL);
    }
    lily_log("play: %s %dx%d %dfps frames=%u pictures=%d audio=%dHz x%d", path, vw, vh, fps, (unsigned)total_frames, nreal, arate, achan);
    return 1;
}

void player_close(void);

#ifdef PLAYER_HOST_TEST
void player_test_play(void) { aseek_sample = 0; agen++; playing = 1; }
#endif

#ifndef PLAYER_HOST_TEST
/* ---------- on-screen player ---------- */
static vita2d_texture *vtex[2];
static int vcur, have_pic, ov_t;
static struct { int on, x0, y0, x, y, moved, bar, wait_release; } t;
static uint64_t scrub_us;

#define BAR_X0 110
#define BAR_X1 850
#define BAR_Y 492

static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
static uint64_t duration(void) { return (uint64_t)total_frames * us_per_frame; }
static uint64_t cur_pos(void) {
    uint64_t p = playing ? pos_base + (now_us() - t_play) : pos_base, d = duration();
    return p > d ? d : p;
}

static void audio_to(uint64_t pos) { aseek_sample = pos * (uint64_t)arate / 1000000u; agen++; }

static void do_play(void) {
    if (ended || pos_base >= duration()) { pos_base = 0; core_seek(0); ended = 0; }
    t_play = now_us();
    audio_to(pos_base);
    playing = 1;
}

static void do_pause(void) {
    if (!playing) return;
    pos_base = cur_pos();
    play_wall += now_us() - t_play;
    playing = 0;
}

static void do_seek(int64_t pos) {
    int64_t d = (int64_t)duration();
    if (pos < 0) pos = 0;
    if (pos > d) pos = d;
    if (playing) play_wall += now_us() - t_play;
    pos_base = (uint64_t)pos;
    t_play = now_us();
    ended = 0;
    core_seek(pos_base);
    if (playing) audio_to(pos_base);
}

static void play_tri(float x, float y, float s, unsigned int c) {
    for (float dy = -s; dy <= s; dy += 1.f) vita2d_draw_rectangle(x - s * .6f, y + dy, s * 1.6f * (1.f - fabsf(dy) / s), 1, c);
}

static void fmt_time(char *b, int n, uint64_t us) {
    unsigned s = (unsigned)(us / 1000000u);
    snprintf(b, n, "%u:%02u", s / 60, s % 60);
}

int player_update(unsigned int pressed, const SceTouchData *td) {
    if (!active) return 0;
    if (!vtex[0]) {
        for (int i = 0; i < 2; i++) {
            vtex[i] = vita2d_create_empty_texture(vw, vh);
            if (vtex[i]) vita2d_texture_set_filters(vtex[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
        memset(&t, 0, sizeof t);
        t.wait_release = 1;
        ov_t = 150;
        do_play();
    }
    if (pressed) ov_t = 150;
    if (pressed & SCE_CTRL_CIRCLE) return 0;
    if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_START)) { if (playing) do_pause(); else do_play(); }
    if (pressed & SCE_CTRL_LEFT) do_seek((int64_t)cur_pos() - 5000000);
    if (pressed & SCE_CTRL_RIGHT) do_seek((int64_t)cur_pos() + 5000000);
    if (pressed & SCE_CTRL_LTRIGGER) do_seek((int64_t)cur_pos() - 15000000);
    if (pressed & SCE_CTRL_RTRIGGER) do_seek((int64_t)cur_pos() + 15000000);

    /* touch: tap = play/pause, top-left = back, drag on the bar = scrub, swipe = +-5 s */
    int down = td && td->reportNum > 0;
    if (t.wait_release) { if (!down) t.wait_release = 0; }
    else if (down) {
        int x = td->report[0].x / 2, y = td->report[0].y / 2;
        if (!t.on) { memset(&t, 0, sizeof t); t.on = 1; t.x0 = t.x = x; t.y0 = t.y = y; t.bar = y > BAR_Y - 40 && ov_t > 0; }
        t.x = x; t.y = y;
        if (abs(x - t.x0) > 12 || abs(y - t.y0) > 12) t.moved = 1;
        ov_t = 150;
        if (t.bar) {
            float f = (float)(x - BAR_X0) / (BAR_X1 - BAR_X0);
            scrub_us = (uint64_t)((f < 0 ? 0 : f > 1 ? 1 : f) * duration());
        }
    } else if (t.on) {
        t.on = 0;
        int dx = t.x - t.x0, dy = t.y - t.y0;
        if (t.bar) do_seek((int64_t)scrub_us);
        else if (!t.moved && t.x0 < 150 && t.y0 < 70) return 0;
        else if (!t.moved) { if (playing) do_pause(); else do_play(); }
        else if (abs(dx) > 80 && abs(dx) > abs(dy) * 3 / 2) do_seek((int64_t)cur_pos() + (dx > 0 ? 5000000 : -5000000));
    }

    uint64_t pos = cur_pos();
    if (playing && pos >= duration()) { do_pause(); pos_base = duration(); ended = 1; ov_t = 150; }
    const uint8_t *pic = player_core_tick(pos);
    if (pic && vtex[0]) {
        vita2d_wait_rendering_done();
        vcur ^= 1;
        uint8_t *d = vita2d_texture_get_datap(vtex[vcur]);
        int st = vita2d_texture_get_stride(vtex[vcur]);
        for (int y = 0; y < vh; y++) memcpy(d + y * st, pic + y * vw * 4, vw * 4);
        have_pic = 1;
        if (playing) shown_frames++;
    }
    if (playing && ov_t > 0 && !t.on) ov_t--;
    return 1;
}

void player_draw(void) {
    char a[16], b[16], buf[64];
    vita2d_draw_rectangle(0, 0, W, H, RGBA8(0, 0, 0, 255));
    if (have_pic && vtex[vcur]) {
        /* always the whole screen. Vertical clips lie across it, the way the Vita was held
         * to record them (older clips don't say which way: assume its right side down) */
        if (vh > vw) {
            float s = fmaxf((float)W / vh, (float)H / vw);
            vita2d_draw_texture_scale_rotate(vtex[vcur], W / 2, H / 2, s, s, vrot == 3 ? 1.5707963f : -1.5707963f);
        } else {
            float s = fmaxf((float)W / vw, (float)H / vh);
            vita2d_draw_texture_scale(vtex[vcur], (W - vw * s) / 2, (H - vh * s) / 2, s, s);
        }
    } else {
        txt(W / 2, H / 2, .8f, 200, "loading…", 1);
    }
    if (ov_t <= 0 && playing) return;
    uint64_t d = duration(), p = t.on && t.bar ? scrub_us : cur_pos();
    vita2d_draw_rectangle(0, 0, W, 72, RGBA8(12, 10, 24, 140));
    vita2d_draw_rectangle(0, BAR_Y - 34, W, H - BAR_Y + 34, RGBA8(12, 10, 24, 150));
    txt(26, 46, .8f, 240, "‹  back", 0);
    const char *name = strrchr(path, '/');
    txt(934, 46, .62f, 200, name ? name + 1 : path, 2);
    if (!playing) {
        vita2d_draw_fill_circle(W / 2, H / 2, 44, RGBA8(12, 10, 24, 150));
        ring(W / 2, H / 2, 44, 2, RGBA8(255, 255, 255, 230));
        play_tri(W / 2 + 5, H / 2, 18, RGBA8(255, 255, 255, 245));
    }
    fmt_time(a, sizeof a, p);
    fmt_time(b, sizeof b, d);
    txt(BAR_X0 - 16, BAR_Y + 7, .66f, 235, a, 2);
    txt(BAR_X1 + 16, BAR_Y + 7, .66f, 235, b, 0);
    float f = d ? (float)p / d : 0, kx = BAR_X0 + f * (BAR_X1 - BAR_X0);
    vita2d_draw_rectangle(BAR_X0, BAR_Y - 2, BAR_X1 - BAR_X0, 4, RGBA8(255, 255, 255, 80));
    vita2d_draw_rectangle(BAR_X0, BAR_Y - 2, kx - BAR_X0, 4, RGBA8(255, 255, 255, 235));
    vita2d_draw_fill_circle(kx, BAR_Y, t.on && t.bar ? 10 : 7, RGBA8(255, 255, 255, 255));
    snprintf(buf, sizeof buf, "×  %s     ←  →  5 s     ○  back", playing ? "pause" : ended ? "replay" : "play");
    txt(W / 2, 530, .64f, 220, buf, 1);
}
#endif

void player_close(void) {
    if (!active) return;
#ifndef PLAYER_HOST_TEST
    if (playing) play_wall += now_us() - t_play;
#endif
    quit = 1;
    playing = 0;
    for (int i = 0; i < NDEC; i++) if (dec_th[i] >= 0) { sceKernelWaitThreadEnd(dec_th[i], NULL, NULL); sceKernelDeleteThread(dec_th[i]); dec_th[i] = -1; }
    if (aud_th >= 0) { sceKernelWaitThreadEnd(aud_th, NULL, NULL); sceKernelDeleteThread(aud_th); aud_th = -1; }
#ifndef PLAYER_HOST_TEST
    vita2d_wait_rendering_done();
    for (int i = 0; i < 2; i++) if (vtex[i]) { vita2d_free_texture(vtex[i]); vtex[i] = NULL; }
    have_pic = 0;
#endif
    lily_log("play: closed  decoded=%d avg=%d.%dms  shown=%u in %u ms (%u fps)  decoders=%d",
             decoded, decoded ? decode_ms_x10 / decoded / 10 : 0, decoded ? decode_ms_x10 / decoded % 10 : 0,
             (unsigned)shown_frames, (unsigned)(play_wall / 1000),
             play_wall ? (unsigned)(shown_frames * 1000000u / play_wall) : 0, n_dec_threads);
    lily_log("play: card %d reads, %d us each", card_reads, card_reads ? card_us / card_reads : 0);
    for (int i = 0; i < NSLOT; i++) { free(slot_buf[i]); slot_buf[i] = NULL; }
    free(blk_mem); blk_mem = NULL;
    free(vf); free(ac); vf = NULL; ac = NULL;
    if (mtx >= 0) { sceKernelDeleteMutex(mtx); mtx = -1; }
    active = 0;
}
