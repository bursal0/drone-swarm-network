/* viewer.h — what main.c and gui.c share. */
#ifndef VIEWER_H
#define VIEWER_H

#include "chan.h"
#include "swarm.h"

typedef struct {
    chan_t *chan;
    int     text;               /* 1: the center's text frames (fifo:), 0: binary Frames */
} Viewer;

int viewer_open(Viewer *v, const char *addr);
/* The next frame. 1: good, 0: torn, -1: no more frames, -2: none within timeout_ms (>= 0). */
int viewer_next(Viewer *v, Frame *f, int timeout_ms);

int viewer_has_gui(void);       /* gui.c: 1 when built with SDL2 */
int viewer_gui(Viewer *v);      /* gui.c: the window; returns the exit status */
/* web.c: a web page at http_addr that shows the frames of source and, if center is not NULL,
 * steers that center (operator commands). Runs until Ctrl-C. */
int viewer_web(Viewer *v, const char *source, const char *center, const char *http_addr);

#endif
