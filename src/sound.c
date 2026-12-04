#include "sound.h"
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>

#define RATE 48000
#define GRAIN 256
#define CHIME_LEN (GRAIN * 120) /* ~0.64 s */

static int16_t chime[CHIME_LEN];
static SceUID sem = -1, thread = -1;
static volatile int quit = 0;

static int audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, RATE, SCE_AUDIO_OUT_MODE_MONO);
    if (port < 0) return 0;
    int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    while (!quit) {
        sceKernelWaitSema(sem, 1, NULL);
        if (quit) break;
        for (int i = 0; i < CHIME_LEN; i += GRAIN) sceAudioOutOutput(port, chime + i);
    }
    sceAudioOutReleasePort(port);
    return 0;
}

void sound_init(void) {
    /* E6 then B6 sine bells with soft decay, plus a tiny shutter tick */
    uint32_t seed = 1234567;
    for (int i = 0; i < CHIME_LEN; i++) {
        float t = (float)i / RATE, s = 0.f;
        s += 0.32f * sinf(2.f * 3.14159265f * 1318.5f * t) * expf(-t / 0.12f);
        if (t > 0.07f) { float u = t - 0.07f; s += 0.26f * sinf(2.f * 3.14159265f * 1975.5f * u) * expf(-u / 0.22f) * fminf(1.f, u * 400.f); }
        if (t < 0.006f) { seed = seed * 1664525u + 1013904223u; s += ((int)(seed >> 16 & 0xFFFF) - 32768) / 32768.f * 0.25f * (1.f - t / 0.006f); }
        float a = fminf(1.f, t * 2000.f);
        int v = (int)(s * a * 12000.f);
        chime[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    sem = sceKernelCreateSema("chime", 0, 0, 4, NULL);
    thread = sceKernelCreateThread("chime", audio_thread, 0x10000100, 0x4000, 0, 0, NULL);
    if (thread >= 0) sceKernelStartThread(thread, 0, NULL);
}

void sound_shutter(void) { if (sem >= 0) sceKernelSignalSema(sem, 1); }

void sound_quit(void) {
    quit = 1;
    if (sem >= 0) sceKernelSignalSema(sem, 1);
    if (thread >= 0) { sceKernelWaitThreadEnd(thread, NULL, NULL); sceKernelDeleteThread(thread); }
}
