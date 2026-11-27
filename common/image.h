/* image.h — the picture of the "mosaic" section: a plain PGM (P2) file (PROTOCOL.md Section 2).
 * Each pixel is 0 (empty) or a color 1..15. The planner puts one drone on each non-empty pixel.
 */
#ifndef IMAGE_H
#define IMAGE_H

#include <stdint.h>
#include "swarm.h"

typedef struct {
    int     w, h;                               /* size in pixels, 1..MAX_STAGE        */
    uint8_t pix[MAX_STAGE * MAX_STAGE];         /* row by row: pixel (x, y) is pix[y * w + x] */
} Image;

/* Read a P2 PGM file. 0 on success; -1 after printing why to stderr. */
int image_load(const char *path, Image *img);

/* The color at (x, y), or 0 outside the picture. */
int image_at(const Image *img, int x, int y);

#endif
