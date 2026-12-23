#include "fast.h"
#include "save.h"
#include <string.h>
#include <psp2/kernel/dmac.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

static int use_dma;
static SceUID mtx = -1;

static void fill(uint32_t *p, uint32_t n, uint32_t seed) { for (uint32_t i = 0; i < n / 4; i++) p[i] = i * 2654435761u + seed; }
static int same(const uint32_t *p, uint32_t n, uint32_t seed) {
    for (uint32_t i = 0; i < n / 4; i++) if (p[i] != i * 2654435761u + seed) return 0;
    return 1;
}
static uint32_t now(void) { return (uint32_t)sceKernelGetProcessTimeWide(); }

void fast_init(void *vram, void *ram, uint32_t n) {
    uint32_t in_dma = 0, out_dma = 0, in_cpu, out_cpu, t;
    int ok = 1;
    mtx = sceKernelCreateMutex("dma", 0, 0, NULL);
    /* twice with different data: the second round fails if the caches still hold the first */
    for (uint32_t s = 1; s <= 2 && ok; s++) {
        fill(ram, n, s);
        t = now(); ok = sceDmacMemcpy(vram, ram, n) >= 0; out_dma = now() - t;
        ok = ok && same(vram, n, s);
        fill(vram, n, s + 10);
        t = now(); ok = ok && sceDmacMemcpy(ram, vram, n) >= 0; in_dma = now() - t;
        ok = ok && same(ram, n, s + 10);
    }
    t = now(); memcpy(vram, ram, n); out_cpu = now() - t;
    t = now(); memcpy(ram, vram, n); in_cpu = now() - t;
    use_dma = ok && mtx >= 0 && in_dma + out_dma < in_cpu + out_cpu;
    lily_log("copy: dma %s, from video memory %u us (cpu %u), to it %u us (cpu %u) -> %s", ok ? "ok" : "WRONG",
             (unsigned)in_dma, (unsigned)in_cpu, (unsigned)out_dma, (unsigned)out_cpu, use_dma ? "dma" : "cpu");
}

void fast_copy(void *dst, const void *src, uint32_t n) {
    if (use_dma) {
        sceKernelLockMutex(mtx, 1, NULL);
        int r = sceDmacMemcpy(dst, src, n);
        sceKernelUnlockMutex(mtx, 1);
        if (r >= 0) return;
    }
    memcpy(dst, src, n);
}
