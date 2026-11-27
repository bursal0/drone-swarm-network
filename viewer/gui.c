/* gui.c — the viewer's window (SDL2).
 *
 * Two threads, so the window never freezes and the viewer never falls behind:
 *   - a reader thread takes frames from the channel as fast as they come and keeps only the
 *     newest one in a mailbox (newest wins, like the center's WATCH mailbox);
 *   - the main thread (SDL wants its window on the main thread) handles the window's events and
 *     draws whatever frame is newest, about 60 times a second.
 * mail_lock guards the mailbox; it is the only lock here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "viewer.h"

#ifndef HAVE_SDL2

int viewer_has_gui(void) { return 0; }

int viewer_gui(Viewer *v)
{
    (void)v;
    fprintf(stderr, "viewer: built without SDL2: use --text or --check\n");
    return 2;
}

#else

#include <SDL.h>
#include <pthread.h>

#define CELL 14                             /* pixels per stage cell */
#define TOP  4                              /* a thin bar at the top: the show's progress */

static pthread_mutex_t mail_lock = PTHREAD_MUTEX_INITIALIZER;
static Frame           mail;                /* the newest frame ...          */
static int             have_mail, mail_new; /* ... whether there is one, and is it unseen */
static int             reader_done, torn, quit;

/* Colors 0..15: 0 is "light off" (barely visible), 1..14 run round the rainbow from red through
 * yellow, green and blue to magenta, 15 is white. So a picture whose colors count up (the heart:
 * 1 on the left round to 14 on the right) shows as one smooth rainbow. */
static const Uint8 palette[16][3] = {
    {32, 32, 42},    {247, 49, 49},  {247, 125, 49}, {247, 201, 49},
    {216, 247, 49},  {140, 247, 49}, {64, 247, 49},  {49, 247, 110},
    {49, 247, 186},  {49, 232, 247}, {49, 156, 247}, {49, 79, 247},
    {95, 49, 247},   {171, 49, 247}, {247, 49, 247}, {240, 240, 240},
};

int viewer_has_gui(void) { return 1; }

static void *reader(void *arg)
{
    Viewer *v = arg;
    static Frame f;
    for (;;) {
        int r = viewer_next(v, &f, 200);           /* wake now and then to see quit */
        pthread_mutex_lock(&mail_lock);
        if (r == -2) {
            reader_done = quit;
        } else if (r < 0) {
            reader_done = 1;
        } else if (r == 0) {
            torn++;
        } else {
            mail = f;
            have_mail = mail_new = 1;
            if (f.finished) reader_done = 1;
        }
        int done = reader_done;
        pthread_mutex_unlock(&mail_lock);
        if (done) return NULL;
    }
}

static void draw(SDL_Renderer *r, const Frame *f)
{
    SDL_SetRenderDrawColor(r, 12, 12, 20, 255);
    SDL_RenderClear(r);

    /* progress bar: green while flying, yellow when paused, white when finished */
    int done = f->last_beat > 0 ? (f->beat + 1) * f->w * CELL / (f->last_beat + 1) : 0;
    if (f->finished) SDL_SetRenderDrawColor(r, 240, 240, 240, 255);
    else if (f->paused) SDL_SetRenderDrawColor(r, 250, 200, 40, 255);
    else SDL_SetRenderDrawColor(r, 60, 200, 90, 255);
    SDL_Rect bar = {0, 0, done, TOP};
    SDL_RenderFillRect(r, &bar);

    for (int i = 0; i < f->n_captains * f->n_followers && i < MAX_DRONES; i++) {
        const DroneView *d = &f->drones[i];
        if (d->state == DRONE_NONE) continue;
        SDL_Rect cell = {d->x * CELL + 2, TOP + d->y * CELL + 2, CELL - 4, CELL - 4};
        if (d->state == DRONE_LOST) {                       /* lost: a grey cross */
            SDL_SetRenderDrawColor(r, 140, 140, 140, 255);
            SDL_RenderDrawLine(r, cell.x, cell.y, cell.x + cell.w, cell.y + cell.h);
            SDL_RenderDrawLine(r, cell.x + cell.w, cell.y, cell.x, cell.y + cell.h);
            continue;
        }
        const Uint8 *c = palette[d->color & 15];
        SDL_SetRenderDrawColor(r, c[0], c[1], c[2], 255);
        SDL_RenderFillRect(r, &cell);
    }
    SDL_RenderPresent(r);
}

int viewer_gui(Viewer *v)
{
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "viewer: SDL: %s\n", SDL_GetError());
        return 2;
    }
    pthread_t tid;
    pthread_create(&tid, NULL, reader, v);
    /* No frame, no window: the size of the stage comes with the first frame, and the center
     * sends frames only once the show has started (when its captains are there). */
    fprintf(stderr, "viewer: the window opens with the first frame (when the show starts)\n");

    SDL_Window *win = NULL;
    SDL_Renderer *ren = NULL;
    static Frame f;
    int running = 1, finished = 0, mouse_x = -1, mouse_y = -1, redraw = 0;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && (e.key.keysym.sym == SDLK_ESCAPE ||
                                                              e.key.keysym.sym == SDLK_q))) {
                running = 0;
            } else if (e.type == SDL_MOUSEMOTION) {         /* hover a drone: its ID in the title */
                mouse_x = e.motion.x / CELL;
                mouse_y = (e.motion.y - TOP) / CELL;
                redraw = 1;
            }
        }
        pthread_mutex_lock(&mail_lock);
        int fresh = mail_new;
        if (fresh) {
            f = mail;                                 /* copy out; draw without the lock */
            mail_new = 0;
        }
        pthread_mutex_unlock(&mail_lock);

        if (fresh || (redraw && win != NULL)) {
            redraw = 0;
            if (win == NULL) {                        /* the first frame tells the size */
                win = SDL_CreateWindow("swarm viewer", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       f.w * CELL, f.h * CELL + TOP, 0);
                ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
                if (win == NULL || ren == NULL) {
                    fprintf(stderr, "viewer: SDL: %s\n", SDL_GetError());
                    break;
                }
            }
            char title[256];
            int len = snprintf(title, sizeof(title), "swarm — beat %d/%d  tempo %d%s%s  collisions %u  speed %u",
                               f.beat, f.last_beat, f.tempo_bpm, f.paused ? "  PAUSED" : "",
                               f.finished ? "  FINISHED" : "", f.collisions, f.speed_violations);
            for (int i = 0; i < f.n_captains * f.n_followers && i < MAX_DRONES; i++) {
                const DroneView *d = &f.drones[i];
                if (d->state != DRONE_NONE && d->x == mouse_x && d->y == mouse_y) {
                    snprintf(title + len, sizeof(title) - len, "   |   drone %d: zone %d slot %d at (%d,%d) color %d %s",
                             i, i / f.n_followers, i % f.n_followers, d->x, d->y, d->color,
                             d->state == DRONE_LOST ? "LOST" : "ok");
                    break;
                }
            }
            SDL_SetWindowTitle(win, title);
            draw(ren, &f);
            if (!fresh) {
                SDL_Delay(16);
                continue;                                 /* only the title changed */
            }
            finished = f.finished;
            const char *shot = getenv("VIEWER_SNAPSHOT");      /* for the report: save the */
            if (shot != NULL && (finished || f.beat == atoi(getenv("VIEWER_SNAPSHOT_BEAT") ? getenv("VIEWER_SNAPSHOT_BEAT") : "-9"))) {
                int w, h;                                      /* window as a BMP picture  */
                SDL_GetRendererOutputSize(ren, &w, &h);
                SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
                if (s && SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch) == 0) {
                    char name[512];
                    snprintf(name, sizeof(name), "%s-%d.bmp", shot, f.beat);
                    SDL_SaveBMP(s, name);
                }
                SDL_FreeSurface(s);
                if (finished && getenv("VIEWER_EXIT_AT_END")) running = 0;
            }
        }
        SDL_Delay(16);                                /* ~60 times a second */
    }
    /* The window stays open after the show (to look at the last frame) until it is closed.
     * Closed early: tell the reader to stop (it looks every 200 ms) and wait for it, so main()
     * can close the channel safely afterwards. */
    if (ren) SDL_DestroyRenderer(ren);
    if (win) SDL_DestroyWindow(win);
    SDL_Quit();
    pthread_mutex_lock(&mail_lock);
    quit = 1;
    pthread_mutex_unlock(&mail_lock);
    pthread_join(tid, NULL);
    int t = torn;
    return t == 0 && finished ? 0 : 1;
}

#endif
