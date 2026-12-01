/* captains.c — zones, and the session of each captain.
 *
 * Each captain has a thread of its own (from clients.c) that reads its lines. Zones are handed
 * out in order: before the show, the first free zone; after the show started, only a zone whose
 * captain died; otherwise the captain waits as a standby. When a captain dies, its drones are
 * shown LOST where they were, and the oldest standby takes its zone at once (PROTOCOL.md 4).
 */
#include "center.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZONE_TEXT_MAX 8192      /* ASSIGN + up to 64 PLACE + up to 16 THEME lines fit easily */

/* ------------------------------------------------------------------------------- the stage */

/* Where the vertical strips end. A drone never leaves its zone, so for the mosaic each zone should
 * hold about as many image pixels as it has drones: with equal widths the heart gives 41, 42, 42
 * and 55 pixels to 46-drone zones (holes in one zone, idle drones in the others). So the borders
 * are put where the pixels are shared out evenly, keeping every strip at least min_w wide.
 * Without an image (or an empty one) the strips are equally wide. */
static void zone_borders(int n, int w, int h, int *x1)
{
    int min_w = (2 * show.n_followers + h - 1) / h;    /* room for the drones, spaced out */
    if (min_w < 2) min_w = 2;
    int cum[MAX_STAGE + 1] = {0};                       /* cum[x]: pixels in columns < x */
    for (int x = 0; x < w; x++) {
        cum[x + 1] = cum[x];
        for (int y = 0; y < h; y++)
            if (image_at(&show.image, x, y) > 0) cum[x + 1]++;
    }
    int total = cum[w];
    for (int z = 0; z < n; z++) {
        int end = (z + 1) * w / n - 1;                  /* equal widths */
        if (total > 0 && z < n - 1) {
            int want = (z + 1) * total / n;             /* pixels left of the border */
            end = 0;
            while (end < w - 1 && cum[end + 1] < want) end++;
            /* of this column and the one before, the border nearer to an even share */
            if (end > 0 && want - cum[end] < cum[end + 1] - want) end--;
        }
        int lo = (z == 0 ? 0 : x1[z - 1] + 1) + min_w - 1;
        int hi = w - (n - z - 1) * min_w - 1;
        if (z == n - 1) end = w - 1;
        if (end < lo) end = lo;
        if (end > hi) end = hi;
        x1[z] = end;
    }
}

/* Cut the stage into n_zones vertical strips and give every drone a first cell: in rows from the
 * bottom of its zone, on every other cell so that each drone has room to move. Called by main()
 * before any thread starts. -1 if the zones are too small for the drones. */
int layout_stage(void)
{
    int n = show.n_zones, w = show.score.w, h = show.score.h;
    int ends[MAX_CAPTAINS];
    zone_borders(n, w, h, ends);
    for (int z = 0; z < n; z++) {
        Zone *zn = &show.zones[z];
        zn->x0 = z == 0 ? 0 : ends[z - 1] + 1;
        zn->x1 = ends[z];
        zn->y0 = 0;
        zn->y1 = h - 1;

        int placed = 0;
        DroneView *first = &show.drones[z * show.n_followers];
        /* Two passes: first the cells with even offsets (spaced out), then the others if needed. */
        for (int pass = 0; pass < 2 && placed < show.n_followers; pass++) {
            for (int y = zn->y1; y >= zn->y0 && placed < show.n_followers; y--) {
                for (int x = zn->x0; x <= zn->x1 && placed < show.n_followers; x++) {
                    int spaced = x % 2 == 0 && (zn->y1 - y) % 2 == 0;   /* even stage columns */
                    if (spaced == (pass == 0)) {
                        first[placed].x = (uint8_t)x;
                        first[placed].y = (uint8_t)y;
                        first[placed].color = (uint8_t)(1 + z % (NCOLORS - 1));
                        first[placed].state = DRONE_NONE;   /* not on stage until a captain flies it */
                        placed++;
                    }
                }
            }
        }
        if (placed < show.n_followers) {
            fprintf(stderr, "center: zone %d (%dx%d cells) is too small for %d drones\n",
                    z, zn->x1 - zn->x0 + 1, h, show.n_followers);
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------------ messages */

/* Send text (one or several lines) to a captain. Several threads send to the same captain, so
 * the send lock keeps their lines from mixing. Never called with show.lock held. */
void captain_send(Captain *cap, const char *text, size_t len)
{
    pthread_mutex_lock(&cap->send_lock);
    if (cap->chan != NULL) {
        chan_send(cap->chan, text, len);
    }
    pthread_mutex_unlock(&cap->send_lock);
}

/* Give zone z to cap and write what it must be told: ASSIGN, one PLACE per slot with the drone's
 * current cell, then every THEME (PROTOCOL.md 3.2). Called with show.lock held. Returns the
 * length of the text. */
static int assign_zone(Captain *cap, int z, char *text, size_t cap_len)
{
    Zone *zn = &show.zones[z];
    zn->captain = cap;
    zn->ever_flown = 1;
    cap->zone = z;

    int len = snprintf(text, cap_len, "ASSIGN %d %d %d %d %d %d\n",
                       z, zn->x0, zn->y0, zn->x1, zn->y1, show.n_followers);
    for (int f = 0; f < show.n_followers; f++) {
        DroneView *d = &show.drones[z * show.n_followers + f];
        if (d->state == DRONE_NONE) {
            d->state = DRONE_OK;                   /* on stage from the first beat */
        }                                          /* LOST stays LOST until a POS of the new
                                                    * captain is applied (beat.c) */
        len += snprintf(text + len, cap_len - len, "PLACE %d %d %d %d\n", f, d->x, d->y, d->color);
    }
    for (int s = 0; s < show.score.n_sections; s++) {
        const Section *sec = &show.score.sections[s];
        len += snprintf(text + len, cap_len - len, "THEME %s %d %d %s %s\n",
                        sec->name, sec->start, sec->end, sec->theme, sec->mood);
    }
    return len;
}

/* The zone a newcomer may take now, or -1: before the show any free zone, after it started only
 * one whose captain died (a zone nobody ever flew stays empty). Called with show.lock held. */
static int free_zone(void)
{
    for (int z = 0; z < show.n_zones; z++) {
        if (show.zones[z].captain == NULL && (!show.started || show.zones[z].ever_flown)) {
            return z;
        }
    }
    return -1;
}

/* cap is gone (its connection closed, or it went silent). Its drones hover LOST where they were;
 * the oldest standby takes its zone. Called with show.lock held. If a standby took over, returns
 * it and fills text/len with its assignment, to be sent once the lock is released. */
static Captain *captain_gone(Captain *cap, char *text, int *len)
{
    *len = 0;
    if (!cap->alive) {
        return NULL;                               /* already handled */
    }
    cap->alive = 0;
    int z = cap->zone;
    if (z < 0) {
        fprintf(stderr, "center: standby captain #%d left\n", cap->id);
        return NULL;
    }
    show.zones[z].captain = NULL;
    if (show.stop) {
        return NULL;                               /* the show is ending: not a death */
    }
    show.dead++;
    for (int f = 0; f < show.n_followers; f++) {
        show.drones[z * show.n_followers + f].state = DRONE_LOST;
    }
    fprintf(stderr, "center: captain #%d (zone %d) is dead\n", cap->id, z);

    for (Captain *s = show.captains; s != NULL; s = s->next) {
        if (s->alive && s->zone < 0) {
            *len = assign_zone(s, z, text, ZONE_TEXT_MAX);
            show.takeovers++;
            show.takeover_at[z] = now_ms();        /* Phase 3: the orphans should come back */
            for (int f = 0; f < show.n_followers; f++) {
                int i = z * show.n_followers + f;
                show.awaiting[i] = show.slot_taken[i];
            }
            fprintf(stderr, "center: standby captain #%d takes zone %d\n", s->id, z);
            pthread_cond_broadcast(&show.changed);
            return s;
        }
    }
    pthread_cond_broadcast(&show.changed);
    return NULL;
}

/* ------------------------------------------------------------------------------ a session */

/* The life of one captain's connection, in its own thread. hello is its first line. */
void captain_session(chan_t *c, const char *hello)
{
    int udp_port;
    char extra;
    if (sscanf(hello, "HELLO %d %c", &udp_port, &extra) != 1 || udp_port < 0 || udp_port > 65535) {
        fprintf(stderr, "center: bad HELLO \"%s\": closing\n", hello);
        chan_close(c);
        return;
    }

    Captain *cap = calloc(1, sizeof(*cap));
    if (cap == NULL) {
        chan_close(c);
        return;
    }
    cap->chan = c;
    cap->radio_port = udp_port;
    chan_addr(c, CHAN_REMOTE, cap->host, sizeof(cap->host));   /* where its radio is: Phase 3 */
    pthread_mutex_init(&cap->send_lock, NULL);

    /* Join the list, and take a zone if one is free. */
    char *text = malloc(ZONE_TEXT_MAX);
    int len = 0;
    pthread_mutex_lock(&show.lock);
    cap->id = ++show.next_captain_id;
    cap->alive = 1;
    cap->zone = -1;
    cap->last_heard = now_ms();
    Captain **tail = &show.captains;               /* append: the oldest standby comes first */
    while (*tail != NULL) {
        tail = &(*tail)->next;
    }
    *tail = cap;
    int z = free_zone();
    if (z >= 0 && text != NULL) {
        len = assign_zone(cap, z, text, ZONE_TEXT_MAX);
    }
    pthread_cond_broadcast(&show.changed);
    pthread_mutex_unlock(&show.lock);

    if (len > 0) {
        fprintf(stderr, "center: captain #%d flies zone %d\n", cap->id, z);
        captain_send(cap, text, (size_t)len);
    } else {
        fprintf(stderr, "center: captain #%d waits as a standby\n", cap->id);
    }

    /* Read its lines until it is gone. Wake every 200 ms to notice a death verdict, or the end:
     * after SHUTDOWN a captain hangs up by itself; main sets closing only for those that do not. */
    char line[MAX_LINE];
    for (;;) {
        ssize_t n = chan_recv(c, line, sizeof(line), 200);

        pthread_mutex_lock(&show.lock);
        int over = show.closing || !cap->alive;
        if (n >= 0) {
            cap->last_heard = now_ms();
        }
        int silent = n < 0 && now_ms() - cap->last_heard > CAPTAIN_DEAD_MS;   /* the watchdog */
        pthread_mutex_unlock(&show.lock);
        if (silent && !over) {
            fprintf(stderr, "center: captain #%d silent for %d ms\n", cap->id, CAPTAIN_DEAD_MS);
            break;
        }

        if (n == CHAN_CLOSED || over) {
            break;
        }
        if (n == CHAN_TOOBIG) {
            fprintf(stderr, "center: captain #%d sent a line too long: dropped\n", cap->id);
            continue;
        }
        if (n < 0) {
            continue;                              /* timeout: nothing to read */
        }
        if (strcmp(line, "HEARTBEAT") == 0) {
            continue;                              /* last_heard is all it is for */
        }
        int b, f, x, y, color;
        char extra;
        if (strncmp(line, "POS ", 4) == 0) {
            if (sscanf(line, "POS %d %d %d %d %d %c", &b, &f, &x, &y, &color, &extra) != 5) {
                fprintf(stderr, "center: captain #%d: bad line \"%s\": dropped\n", cap->id, line);
                continue;
            }
            pthread_mutex_lock(&show.lock);
            beat_pos(cap, b, f, x, y, color);
            pthread_mutex_unlock(&show.lock);
        } else if (strncmp(line, "ACK ", 4) == 0) {
            if (sscanf(line, "ACK %d %c", &b, &extra) != 1) {
                fprintf(stderr, "center: captain #%d: bad line \"%s\": dropped\n", cap->id, line);
                continue;
            }
            pthread_mutex_lock(&show.lock);
            beat_ack(cap, b);
            pthread_mutex_unlock(&show.lock);
        } else if (strncmp(line, "LOST ", 5) == 0) {   /* Phase 3: a performer stopped answering */
            if (sscanf(line, "LOST %d %c", &f, &extra) != 1 || f < 0 || f >= show.n_followers) {
                fprintf(stderr, "center: captain #%d: bad line \"%s\": dropped\n", cap->id, line);
                continue;
            }
            pthread_mutex_lock(&show.lock);
            if (cap->zone >= 0) {
                int i = cap->zone * show.n_followers + f;
                show.lost++;
                show.slot_taken[i] = 0;            /* free: a spare may take it */
                show.drones[i].state = DRONE_LOST; /* hovering until a new performer flies it */
                fprintf(stderr, "center: zone %d slot %d is lost\n", cap->zone, f);
                pthread_cond_broadcast(&show.changed);
            }
            pthread_mutex_unlock(&show.lock);
        } else if (strncmp(line, "PLAN_REQ ", 9) == 0) {
            int req;
            char section[32];
            if (sscanf(line, "PLAN_REQ %d %31s %c", &req, section, &extra) != 2) {
                fprintf(stderr, "center: captain #%d: bad line \"%s\": dropped\n", cap->id, line);
                continue;
            }
            planner_submit(cap, req, section);     /* queued, or BUSY: never waits */
        }
        /* Anything else is ignored, as PROTOCOL.md 3 asks. */
    }

    /* It is gone: hand its zone over, then close its connection. */
    Captain *standby;
    pthread_mutex_lock(&show.lock);
    standby = text != NULL ? captain_gone(cap, text, &len) : NULL;
    pthread_mutex_unlock(&show.lock);
    if (standby != NULL) {
        captain_send(standby, text, (size_t)len);
    }
    free(text);

    pthread_mutex_lock(&cap->send_lock);           /* nobody may send while we close */
    chan_close(cap->chan);
    cap->chan = NULL;
    pthread_mutex_unlock(&cap->send_lock);
}

/* ------------------------------------------------------------------------------ the end */

/* Tell every connected captain and standby that the show is over. Called by main() after the
 * accept thread has ended, so the list no longer grows and may be walked without the lock. */
void captains_shutdown(void)
{
    for (Captain *cap = show.captains; cap != NULL; cap = cap->next) {
        captain_send(cap, "SHUTDOWN", 8);
    }
}

/* Free every captain. Called by main() once all connection threads have ended. */
void captains_free(void)
{
    Captain *cap = show.captains;
    while (cap != NULL) {
        Captain *next = cap->next;
        pthread_mutex_destroy(&cap->send_lock);
        free(cap);
        cap = next;
    }
    show.captains = NULL;
}
