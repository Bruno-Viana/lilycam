#pragma once
#include <vita2d.h>

#define W 960
#define H 544

/* drawing helpers shared by the camera screen (main.c) and the gallery */
extern vita2d_pgf *font;
/* white text with a soft dark halo; align 0 = left, 1 = centre, 2 = right */
void txt(float x, float y, float sc, int a, const char *s, int align);
void ring(float cx, float cy, float r, float thick, unsigned int c);
void outline(float x, float y, float w, float h, float t, unsigned int c);
