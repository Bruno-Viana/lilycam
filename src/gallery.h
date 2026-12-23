#pragma once
#include <psp2/touch.h>

/* In-app gallery: a grid of every photo and video lily cam has saved (newest first),
 * a full-screen viewer, and deleting one item or several marked at once.
 * Only lily cam's own copies are deleted; copies exported to the Photos app stay. */
void gallery_open(void);
/* One frame of input. pressed = newly pressed buttons. Returns 0 to go back to the camera. */
int gallery_update(unsigned int pressed, const SceTouchData *td);
void gallery_draw(void);
void gallery_close(void);
