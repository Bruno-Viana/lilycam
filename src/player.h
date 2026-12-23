#pragma once
#include <stdint.h>
#ifndef PLAYER_HOST_TEST
#include <psp2/touch.h>
#endif

/* In-app player for lily cam's own MJPEG + PCM .avi clips.
 * Frames are independent JPEGs, so three threads decode them in parallel with
 * libjpeg-turbo while the main thread shows whichever frame the clock is on;
 * a fourth thread plays the sound. */

/* 1 = playing; 0 = can't (player_error() says why) */
int player_open(const char *path);
void player_close(void);
int player_active(void);
const char *player_error(void);

#ifndef PLAYER_HOST_TEST
/* One frame of input. Returns 0 when the user leaves the player. */
int player_update(unsigned int pressed, const SceTouchData *td);
void player_draw(void);
#endif

/* ---- core, exposed for the host test ---- */
/* Advances to the clock and returns the newest frame to show (RGBA, w x h), or NULL
 * if the picture hasn't changed since the last call. */
const uint8_t *player_core_tick(uint64_t pos_us);
void player_core_info(int *w, int *h, int *fps, uint64_t *duration_us, int *real_frames);
/* frame number (in the file's timeline) of the picture last returned by player_core_tick */
int player_core_shown_frame(void);
