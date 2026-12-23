#pragma once
#include <stdint.h>

/* Big memory copies through the Vita's DMA engine. The CPU reads and writes video memory
 * very slowly (about 13 ms for one camera frame); the DMA engine doesn't. */

/* Checks on this device that DMA copies are correct (both ways, with stale data in the
 * caches) and quicker than memcpy; otherwise fast_copy() is memcpy. vram: at least n bytes
 * of video memory, ram: ordinary memory. Both are overwritten. */
void fast_init(void *vram, void *ram, uint32_t n);
void fast_copy(void *dst, const void *src, uint32_t n);
