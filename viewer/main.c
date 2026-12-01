/* viewer — shows the live stage (PROTOCOL.md 3.6, 6, 7).
 *
 *   viewer --from ADDR [--text | --gui | --check | --web tcp:HOST:PORT [--center ADDR]]
 *
 * ADDR is shm:NAME or file:PATH (binary Frames, each checked with its FNV-1a checksum) or the
 * center's fifo: address (it says WATCH and reads text frames). The viewer only ever reads: it
 * cannot slow the center down. On shm: a slow viewer simply sees the newest frame and skips the
 * ones in between.
 *
 *   --check  read as fast as possible; print CHECK frames=<n> torn=<t> last_beat=<b> finished=<0|1>
 *   --text   draw every frame in the terminal
 *   --gui    a window (SDL2; gui.c), the default when SDL2 is available
 *   --web    a web page at http://HOST:PORT/ (web.c), e.g. --web tcp:127.0.0.1:8080. From the page
 *            the show can also be steered (pause, tempo, kill, stop): the center is --from when that
 *            is the center's fifo:/tcp: address, or --center ADDR.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "chan.h"
#include "frame.h"
#include "swarm.h"
#include "viewer.h"

#define OPEN_TRIES 50          /* 50 x 100 ms: wait up to 5 s for the center */

/* Read one text frame (FRAME line + D lines) into f. 1: a frame, 0: a broken one, -1: the end,
 * -2: no header within a second (only when timeout_ms >= 0). */
static int read_text_frame(chan_t *c, Frame *f, int timeout_ms)
{
    char line[MAX_LINE];
    int beat, last, w, h, nc, nf, tempo, paused, fin;
    unsigned col, spd;
    for (;;) {                                         /* find the next FRAME header */
        ssize_t r = chan_recv(c, line, sizeof(line), 1000);
        if (r == CHAN_CLOSED) return -1;
        if (r < 0) {
            if (timeout_ms >= 0) return -2;            /* nothing yet: the caller may look up */
            continue;
        }
        if (sscanf(line, "FRAME %d %d %d %d %d %d %d %d %d %u %u", &beat, &last, &w, &h, &nc, &nf,
                   &tempo, &paused, &fin, &col, &spd) == 11) break;
    }
    memset(f, 0, sizeof(*f));
    f->beat = beat; f->last_beat = last; f->w = w; f->h = h;
    f->n_captains = nc; f->n_followers = nf; f->tempo_bpm = tempo;
    f->paused = paused; f->finished = fin; f->collisions = col; f->speed_violations = spd;
    int n = nc * nf, ok = n > 0 && n <= MAX_DRONES;
    for (int i = 0; ok && i < n; i++) {
        ssize_t r = chan_recv(c, line, sizeof(line), 1000);
        int id, z, s, x, y, color;
        char state[8];
        if (r < 0 || sscanf(line, "D %d %d %d %d %d %d %7s", &id, &z, &s, &x, &y, &color, state) != 7
            || id < 0 || id >= n) {
            ok = 0;
            break;
        }
        f->drones[id] = (DroneView){(uint8_t)x, (uint8_t)y, (uint8_t)color,
                                    strcmp(state, "ok") == 0 ? DRONE_OK
                                    : strcmp(state, "lost") == 0 ? DRONE_LOST : DRONE_NONE};
    }
    return ok;
}

/* The next frame from any source. 1: good, 0: torn, -1: no more frames. */
int viewer_next(Viewer *v, Frame *f, int timeout_ms)
{
    if (v->text) {
        return read_text_frame(v->chan, f, timeout_ms);
    }
    for (;;) {
        ssize_t r = chan_recv(v->chan, f, sizeof(*f), timeout_ms);
        if (r == CHAN_CLOSED) return -1;
        if (r == CHAN_TIMEOUT) {
            if (timeout_ms >= 0) return -2;            /* nothing yet: the caller may redraw */
            continue;
        }
        if (r != (ssize_t)sizeof(*f)) return 0;
        return frame_ok(f);
    }
}

int viewer_open(Viewer *v, const char *addr)
{
    memset(v, 0, sizeof(*v));
    v->text = strncmp(addr, "fifo:", 5) == 0 || strncmp(addr, "tcp:", 4) == 0;
    v->chan = chan_open(addr, v->text ? CHAN_BOTH : CHAN_RECV);
    if (v->chan == NULL) {
        return -1;
    }
    if (v->text && chan_send(v->chan, "WATCH", 5) < 0) {
        chan_close(v->chan);
        return -1;
    }
    return 0;
}

static void draw_text(const Frame *f)
{
    static char grid[MAX_STAGE][MAX_STAGE + 1];
    int w = f->w, h = f->h;
    if (w > MAX_STAGE || h > MAX_STAGE) return;
    for (int y = 0; y < h; y++) {
        memset(grid[y], '.', w);
        grid[y][w] = '\0';
    }
    for (int i = 0; i < f->n_captains * f->n_followers && i < MAX_DRONES; i++) {
        const DroneView *d = &f->drones[i];
        if (d->state != DRONE_NONE && d->x < w && d->y < h)
            grid[d->y][d->x] = d->state == DRONE_LOST ? 'x' : "0123456789abcdef"[d->color & 15];
    }
    printf("\033[H\033[2Jbeat %d/%d  tempo %d%s%s  collisions %u  speed %u\n", f->beat, f->last_beat,
           f->tempo_bpm, f->paused ? "  PAUSED" : "", f->finished ? "  FINISHED" : "",
           f->collisions, f->speed_violations);
    for (int y = 0; y < h; y++) puts(grid[y]);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);             /* a closed peer: EPIPE, not death */
    const char *addr = NULL;
    enum { GUI, TEXT, CHECK, WEB } mode = viewer_has_gui() ? GUI : TEXT;
    const char *web = NULL, *center = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--from") == 0 && i + 1 < argc) addr = argv[++i];
        else if (strcmp(argv[i], "--text") == 0) mode = TEXT;
        else if (strcmp(argv[i], "--gui") == 0) mode = GUI;
        else if (strcmp(argv[i], "--check") == 0) mode = CHECK;
        else if (strcmp(argv[i], "--web") == 0 && i + 1 < argc) { mode = WEB; web = argv[++i]; }
        else if (strcmp(argv[i], "--center") == 0 && i + 1 < argc) center = argv[++i];
        else {
            fprintf(stderr, "usage: viewer --from ADDR [--text | --gui | --check | --web tcp:HOST:PORT [--center ADDR]]\n");
            return 2;
        }
    }
    if (addr == NULL) {
        fprintf(stderr, "usage: viewer --from ADDR [--text | --gui | --check | --web tcp:HOST:PORT [--center ADDR]]\n");
        return 2;
    }
    /* Started before the center? Its bus or address may not be there yet: keep trying for a
     * few seconds (a file: recording must already exist). */
    Viewer v;
    int tries = strncmp(addr, "file:", 5) == 0 ? 1 : OPEN_TRIES;
    while (viewer_open(&v, addr) != 0) {
        if (--tries <= 0) {
            fprintf(stderr, "viewer: cannot open %s\n", addr);
            return 2;
        }
        if (tries == OPEN_TRIES - 1) {
            fprintf(stderr, "viewer: waiting for %s ...\n", addr);
        }
        usleep(100 * 1000);
    }
    if (mode == WEB) {
        if (center == NULL && v.text) {
            center = addr;                    /* watching the center itself: steer it too */
        }
        return viewer_web(&v, addr, center, web);
    }
    if (mode == GUI) {
        int code = viewer_gui(&v);
        chan_close(v.chan);
        return code;
    }

    static Frame f;
    int frames = 0, torn = 0, last_beat = -1, finished = 0;
    for (;;) {
        int r = viewer_next(&v, &f, -1);
        if (r < 0) break;
        if (r == 0) { torn++; continue; }
        frames++;
        last_beat = f.beat;
        if (mode == TEXT) draw_text(&f);
        if (f.finished) { finished = 1; break; }
    }
    chan_close(v.chan);
    if (mode == CHECK) {
        printf("CHECK frames=%d torn=%d last_beat=%d finished=%d\n", frames, torn, last_beat, finished);
    }
    return torn == 0 && finished ? 0 : 1;
}
