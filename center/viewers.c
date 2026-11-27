/* viewers.c — WATCH: live text frames for viewers (PROTOCOL.md 3.6).
 *
 * The beat thread must never wait for a viewer. So it does not send to them: it only drops the
 * newest frame into one shared mailbox (watch_publish: a copy and a broadcast, nothing more). Each
 * viewer's own thread takes the newest frame from there, formats it and sends it. A slow viewer
 * simply misses frames in between ("newest wins"), which PROTOCOL.md allows.
 *
 * Locks: watch_lock guards the mailbox. It is never held together with show.lock: the beat thread
 * calls watch_publish without show.lock, and a viewer thread reads show.closing only after
 * letting watch_lock go.
 */
#include "center.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t watch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  watch_new = PTHREAD_COND_INITIALIZER;
static Frame           newest;          /* the mailbox: the newest frame ...   */
static unsigned long   newest_seq;      /* ... and how many frames came so far */

void watch_publish(const Frame *f)
{
    pthread_mutex_lock(&watch_lock);
    newest = *f;
    newest_seq++;
    pthread_cond_broadcast(&watch_new);  /* every viewer thread looks */
    pthread_mutex_unlock(&watch_lock);
}

static int format_frame(const Frame *f, char *out, size_t cap)
{
    static const char *states[] = {"none", "ok", "lost"};
    int len = snprintf(out, cap, "FRAME %d %d %d %d %d %d %d %d %d %u %u\n", f->beat,
                       f->last_beat, f->w, f->h, f->n_captains, f->n_followers, f->tempo_bpm,
                       f->paused, f->finished, f->collisions, f->speed_violations);
    int n = f->n_captains * f->n_followers;
    for (int i = 0; i < n && (size_t)len < cap; i++) {
        const DroneView *d = &f->drones[i];
        len += snprintf(out + len, cap - len, "D %d %d %d %d %d %d %s\n", i, i / f->n_followers,
                        i % f->n_followers, d->x, d->y, d->color, states[d->state <= 2 ? d->state : 0]);
    }
    return len;
}

/* The thread of one WATCH connection: send each newest frame until the finished one. */
void watch_session(chan_t *c)
{
    size_t cap = 128 + (size_t)MAX_DRONES * 40;
    char *text = malloc(cap);
    Frame f;
    unsigned long seen = 0;
    fprintf(stderr, "center: a viewer is watching\n");

    pthread_mutex_lock(&watch_lock);
    seen = newest_seq > 0 ? newest_seq - 1 : 0;     /* start with the frame of now, if any */
    pthread_mutex_unlock(&watch_lock);

    while (text != NULL) {
        int got = 0;
        struct timespec until = deadline_in(200);
        pthread_mutex_lock(&watch_lock);
        while (newest_seq == seen) {
            if (pthread_cond_timedwait(&watch_new, &watch_lock, &until) != 0) {
                break;
            }
        }
        if (newest_seq != seen) {
            f = newest;
            seen = newest_seq;
            got = 1;
        }
        pthread_mutex_unlock(&watch_lock);

        if (got) {
            int len = format_frame(&f, text, cap);
            if (chan_send(c, text, (size_t)len) == CHAN_CLOSED || f.finished) {
                break;                               /* the viewer left, or the show is over */
            }
            continue;
        }
        pthread_mutex_lock(&show.lock);              /* nothing new: is the center closing? */
        int closing = show.closing;
        pthread_mutex_unlock(&show.lock);
        if (closing) {
            break;
        }
    }
    free(text);
    chan_close(c);
}
