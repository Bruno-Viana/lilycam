#pragma once
#include <stdint.h>

/* Video recording: the filtered 640x360 frames go through the Vita's hardware JPEG
 * encoder on a background thread and are written, with the microphone, as an
 * MJPEG + PCM .avi in ux0:data/lilycam/videos/. Plays on a PC (VLC, mpv, browsers
 * via ffmpeg); the Vita's own Videos app only takes H.264 MP4, so it won't list them. */
#define REC_DIR "ux0:data/lilycam/videos"
#define REC_ROT_TAG 0x4C494C00u /* "LIL" + rot, in the last reserved field of the avih header */

/* Sets up the encoder once. 0 = recording isn't available (rec_last_error says why). */
int rec_init(void);
/* Opens a new file and starts the clock and the mic. fps = the camera's frame rate,
 * rot = clockwise quarter turns for the whole clip (1 or 3 = a vertical 360x640 video).
 * The first frame is also saved as LILY_x.jpg next to the video (the gallery's poster). */
int rec_start(int fps, int rot);
/* Hands over the newest filtered frame. Never blocks: if the encoder is still busy
 * the frame is skipped and the previous one is held, so the video keeps real time. */
/* Hands a 640x360 frame (memalign 64) over to be recorded. The recorder keeps it and returns
 * another buffer for the next frame; `frame` stays readable until the next call.
 * rot = how the Vita is held for this frame. The clip keeps the shape it started with, and
 * every frame fills it: frames shot the other way round lie on their side. */
uint32_t *rec_frame(uint32_t *frame, int rot);
/* Finishes the file (index + header). 1 = saved. */
int rec_stop(void);
int rec_active(void);
/* 1 once the file is near the AVI size limit: the caller should rec_stop(). */
int rec_full(void);
uint64_t rec_elapsed_us(void);
int rec_has_audio(void);
int rec_mic_muted(void); /* the Vita's own microphone mute is on: clips have no sound */
const char *rec_path(void);
void rec_quit(void);
extern int rec_last_error;
