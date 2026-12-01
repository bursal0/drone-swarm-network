/* beat.c — the beat clock: the heart of the show (PROTOCOL.md Section 5).
 *
 * run_show() runs in main's thread:
 *   1. wait until every zone has a captain and (Phase 3) every slot of a radio captain has a
 *      performer, or --wait seconds passed with at least one captain;
 *   2. for each beat b: send BEAT b to every captain, wait for their ACK b (at most one beat
 *      period), take the POS lines of those that answered, audit, build the Frame, publish it;
 *   3. end with a frame marked finished.
 * The captain threads deliver POS and ACK through beat_pos() and beat_ack().
 */
#include "center.h"
#include "frame.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Only the beat thread touches these: no lock needed. */
static Frame     last_frame;                 /* the last frame published              */
static int       have_frame;                 /* 1 once one was published               */
static DroneView audited[MAX_DRONES];        /* the drones of the last audited beat    */
static int       moved_at[MAX_DRONES];       /* the beat each drone last changed cell  */
static int       have_audited;

/* ------------------------------------------------------------ what the captains report */

void beat_pos(Captain *cap, int b, int f, int x, int y, int color)
{
    int z = cap->zone;
    if (z < 0 || show.expected[z] != cap || b != show.beat || show.acked[z]) {
        return;                    /* not for this beat (a late captain): ignored, PROTOCOL.md 5.3 */
    }
    if (f < 0 || f >= show.n_followers || x < 0 || x >= show.score.w || y < 0 ||
        y >= show.score.h || color < 0 || color >= NCOLORS) {
        fprintf(stderr, "center: captain #%d: POS %d %d %d %d %d is out of range: dropped\n",
                cap->id, b, f, x, y, color);
        return;
    }
    int i = z * show.n_followers + f;
    show.pending[i].x = (uint8_t)x;
    show.pending[i].y = (uint8_t)y;
    show.pending[i].color = (uint8_t)color;
    show.got[i] = 1;
}

void beat_ack(Captain *cap, int b)
{
    int z = cap->zone;
    if (z >= 0 && show.expected[z] == cap && b == show.beat) {
        show.acked[z] = 1;
        pthread_cond_broadcast(&show.changed);   /* the beat thread may be waiting for this */
    }
}

/* ---------------------------------------------------------------------- the beat thread */

/* 1 when every captain that was sent this beat has answered (or died). show.lock held. */
static int all_acked(void)
{
    for (int z = 0; z < show.n_zones; z++) {
        Captain *c = show.expected[z];
        if (c != NULL && c->alive && !show.acked[z]) {
            return 0;
        }
    }
    return 1;
}

static int present(const DroneView *d)
{
    return d->state == DRONE_OK || d->state == DRONE_LOST;
}

/* Count this beat's collisions and speed violations, the same way tests/framecheck does: a cell
 * holding two drones or more counts once; a drone that has not moved for k beats may move 2k
 * cells (a late captain's drones catch up). show.lock held. */
static void audit(int b)
{
    static uint8_t seen[MAX_STAGE + 1][MAX_STAGE + 1];
    memset(seen, 0, sizeof(seen));
    int n = show.n_zones * show.n_followers;

    for (int i = 0; i < n; i++) {
        const DroneView *d = &show.drones[i];
        if (!present(d)) {
            continue;
        }
        if (++seen[d->x][d->y] == 2) {
            show.collisions++;
            fprintf(stderr, "center: beat %d: collision at (%d,%d)\n", b, d->x, d->y);
        }
        const DroneView *p = &audited[i];
        if (!have_audited || !present(p)) {
            moved_at[i] = b;                         /* it just appeared */
        } else if (p->x != d->x || p->y != d->y) {
            int dt = b - moved_at[i];
            if (dt < 1 || abs(d->x - p->x) > MAX_SPEED * dt || abs(d->y - p->y) > MAX_SPEED * dt) {
                show.speed_violations++;
                fprintf(stderr, "center: beat %d: drone %d jumped (%d,%d) -> (%d,%d)\n",
                        b, i, p->x, p->y, d->x, d->y);
            }
            moved_at[i] = b;
        }
    }
    memcpy(audited, show.drones, sizeof(audited));
    have_audited = 1;
}

/* The frame of beat b, from the show as it is now. show.lock held. */
static void build_frame(Frame *f, int b, int finished)
{
    memset(f, 0, sizeof(*f));
    f->beat = b;
    f->last_beat = show.score.last_beat;
    f->w = (uint16_t)show.score.w;
    f->h = (uint16_t)show.score.h;
    f->n_captains = (uint16_t)show.n_zones;
    f->n_followers = (uint16_t)show.n_followers;
    f->tempo_bpm = (uint16_t)show.tempo;
    f->paused = (uint8_t)show.paused;
    f->finished = (uint8_t)finished;
    f->collisions = (uint32_t)show.collisions;
    f->speed_violations = (uint32_t)show.speed_violations;
    memcpy(f->drones, show.drones, sizeof(DroneView) * (size_t)(show.n_zones * show.n_followers));
    frame_seal(f);
}

/* Send a frame to the bus and the recording. Called WITHOUT show.lock: neither ever waits long
 * (shm: never waits at all), but the rule is the rule. */
static void publish(const Frame *f)
{
    if (show.bus != NULL) {
        chan_send(show.bus, f, sizeof(*f));
    }
    if (show.record != NULL) {
        chan_send(show.record, f, sizeof(*f));
    }
    watch_publish(f);
    last_frame = *f;
    have_frame = 1;
}

/* The last frame again, with paused / tempo / finished as they are now: the same beat, the same
 * cells (framecheck accepts a repeated beat, for example while paused). */
static void publish_repeat(int finished)
{
    if (!have_frame) {
        return;
    }
    Frame f = last_frame;
    pthread_mutex_lock(&show.lock);
    f.paused = (uint8_t)show.paused;
    f.tempo_bpm = (uint16_t)show.tempo;
    pthread_mutex_unlock(&show.lock);
    f.finished = (uint8_t)finished;
    frame_seal(&f);
    publish(&f);
}

/* Step 1: wait for the captains (PROTOCOL.md 5.2). 0 to start, -1 if stopped first. */
static int wait_for_start(void)
{
    long long since = now_ms();
    pthread_mutex_lock(&show.lock);
    for (;;) {
        if (show.stop) {
            pthread_mutex_unlock(&show.lock);
            return -1;
        }
        int flown = 0, empty_slots = 0;
        for (int z = 0; z < show.n_zones; z++) {
            Captain *c = show.zones[z].captain;
            flown += c != NULL;
            for (int f = 0; c != NULL && c->radio_port > 0 && f < show.n_followers; f++) {
                empty_slots += !show.slot_taken[z * show.n_followers + f];   /* Phase 3 */
            }
        }
        if ((flown == show.n_zones && empty_slots == 0) ||
            (flown > 0 && now_ms() - since >= (long long)show.opt.wait_sec * 1000)) {
            break;
        }
        struct timespec until = deadline_in(100);    /* look again at least every 100 ms */
        pthread_cond_timedwait(&show.changed, &show.lock, &until);
    }
    show.started = 1;
    pthread_mutex_unlock(&show.lock);
    fprintf(stderr, "center: the show starts\n");
    return 0;
}

/* While paused, keep the clock still; show the pause on the bus now and then. */
static void hold_while_paused(void)
{
    pthread_mutex_lock(&show.lock);
    while (show.paused && !show.stop) {
        pthread_mutex_unlock(&show.lock);
        publish_repeat(0);
        pthread_mutex_lock(&show.lock);
        struct timespec until = deadline_in(250);
        pthread_cond_timedwait(&show.changed, &show.lock, &until);
    }
    pthread_mutex_unlock(&show.lock);
}

void run_show(void)
{
    if (wait_for_start() != 0) {
        return;
    }

    int last = show.score.last_beat;
    int finished = 0;
    for (int b = 0; b <= last && !finished; b++) {
        hold_while_paused();

        /* a) Who flies this beat: every zone whose captain is alive. */
        long long t0 = now_ms();
        Captain *to[MAX_CAPTAINS];
        int n_to = 0;
        pthread_mutex_lock(&show.lock);
        if (show.stop) {
            pthread_mutex_unlock(&show.lock);
            break;
        }
        show.beat = b;
        int tempo = show.tempo;
        memset(show.got, 0, sizeof(show.got));
        for (int z = 0; z < show.n_zones; z++) {
            Captain *c = show.zones[z].captain;
            show.expected[z] = c != NULL && c->alive ? c : NULL;
            show.acked[z] = 0;
            if (show.expected[z] != NULL) {
                to[n_to++] = c;
            }
        }
        pthread_mutex_unlock(&show.lock);

        /* b) BEAT b to each of them (without the lock). */
        char msg[32];
        int len = snprintf(msg, sizeof(msg), "BEAT %d", b);
        for (int k = 0; k < n_to; k++) {
            captain_send(to[k], msg, (size_t)len);
        }

        /* c) Wait for their ACK: at most one beat period (tempo 0: at most CAPTAIN_DEAD_MS). */
        int period = tempo > 0 ? 60000 / tempo : CAPTAIN_DEAD_MS;
        struct timespec until = deadline_in(period - (int)(now_ms() - t0));
        pthread_mutex_lock(&show.lock);
        while (!show.stop && !all_acked()) {
            if (pthread_cond_timedwait(&show.changed, &show.lock, &until) != 0) {
                break;                                   /* the beat period is over */
            }
        }

        /* d) Take the cells of the captains that answered; the late ones keep their old cells.
         *    A drone LOST since its captain died is flying again (ok) from the first POS of the
         *    captain that took its zone over: until then the frames show it LOST. */
        for (int z = 0; z < show.n_zones; z++) {
            Captain *c = show.expected[z];
            if (c == NULL) {
                continue;
            }
            if (!show.acked[z]) {
                if (c->alive && !show.stop) {
                    show.late++;
                    fprintf(stderr, "center: beat %d: captain #%d (zone %d) is late\n", b, c->id, z);
                }
                continue;
            }
            for (int f = 0; f < show.n_followers; f++) {
                int i = z * show.n_followers + f;
                if (show.got[i]) {
                    show.drones[i].state = DRONE_OK;
                    show.drones[i].x = show.pending[i].x;
                    show.drones[i].y = show.pending[i].y;
                    show.drones[i].color = show.pending[i].color;
                }
            }
        }

        /* e) Audit, then build the frame of this beat. */
        audit(b);
        finished = b == last || show.stop;
        show.beats_flown = b + 1;
        Frame frame;
        build_frame(&frame, b, finished);
        pthread_mutex_unlock(&show.lock);

        /* f) Publish it. */
        publish(&frame);

        /* g) Keep the tempo: the next beat starts one period after this one did. */
        if (!finished && tempo > 0) {
            struct timespec next = deadline_in(period - (int)(now_ms() - t0));
            pthread_mutex_lock(&show.lock);
            while (!show.stop) {
                if (pthread_cond_timedwait(&show.changed, &show.lock, &next) != 0) {
                    break;
                }
            }
            pthread_mutex_unlock(&show.lock);
        }
    }

    /* Stopped between two beats: the last frame must still say finished. */
    if (have_frame && !last_frame.finished) {
        publish_repeat(1);
    }
}
