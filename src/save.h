#pragma once
#include <stdint.h>

#define SAVE_W 960
#define SAVE_H 544

enum { SAVE_FAILED = 0, SAVE_GALLERY = 1, SAVE_FILE = 2 };

/* lily cam's own copy of every photo; the in-app gallery lists this folder */
#define SAVE_DIR "ux0:data/lilycam/photos"

int save_init(void);
/* appends one line to ux0:data/lilycam/log.txt (readable over FTP) */
void lily_log(const char *fmt, ...);
/* Takes a 640x360 picture (memalign 64) and returns right away; 0 = too many are still being
 * saved, nothing was taken. In the background it is upscaled to 960x544 (like the stock
 * camera), turned rot x 90° clockwise (1 or 3 = a vertical 544x960 photo), written to
 * SAVE_DIR as a JPEG, then exported into the Photos app. */
int save_photo(const uint32_t *frame, int rot);
/* Call every frame: SAVE_* once for each photo that has been dealt with, else -1.
 * SAVE_FILE = only our copy exists (error = the export's code). */
int save_result(int *error);
/* Returns once every photo taken so far is in SAVE_DIR (exports may still be running). */
void save_wait_files(void);
/* Finishes everything that is waiting, exports included. */
void save_quit(void);
