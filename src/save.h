#pragma once
#include <stdint.h>

#define SAVE_W 960
#define SAVE_H 544

enum { SAVE_FAILED = 0, SAVE_GALLERY = 1, SAVE_FILE = 2 };

/* every saved photo's path, one per line, oldest first (read by the in-app gallery) */
#define SAVE_LIST "ux0:data/lilycam/photos.txt"

int save_init(void);
/* Upscales the 640x360 frame to 960x544 (like the stock camera), encodes JPEG,
 * always keeps a copy in ux0:data/lilycam/photos/, then exports it into the
 * Photos app. SAVE_FILE = only our copy exists (save_last_error = export code). */
int save_photo(const uint32_t *frame, int stride);
extern int save_last_error;
