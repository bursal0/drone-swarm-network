/* performers.c — JOIN and ORPHANED: giving performers a slot (PROTOCOL.md 3.4, Phase 3).
 *
 * A performer talks to the center only to get a slot: it connects, says JOIN (or ORPHANED after
 * its captain went silent), gets one answer, and the connection is closed. From then on it flies
 * with its captain over the UDP radio.
 *
 *   REHOME <leader> <f> <host> <udp_port>   fly slot f of zone leader; its captain's radio is there
 *   LAND <f>                                there is nothing for you: exit
 *
 * Each such connection has its own thread (clients.c), like every other one, so a spare that waits
 * for a slot keeps only its own thread waiting: never the beat loop.
 *
 * Order matters: the captain hears ADOPT <f> BEFORE the performer hears REHOME, so that when the
 * performer's first NEXT reaches the captain, the captain already expects it.
 */
#include "center.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define SPARE_LOOK_MS 200       /* a waiting spare looks for a free slot at least this often */

/* The first free slot of a zone flown by a live radio captain: its drone index, and the captain
 * in *cap. -1 if none. show.lock held.
 * A slot whose captain died is kept for its orphan (ORPHANED brings it back). But a performer may
 * have died before its captain, and it will never come back: so after PERFORMER_LOST_MS the slot
 * is free again, and a spare may have it. */
static int free_slot(Captain **cap)
{
    for (int z = 0; z < show.n_zones; z++) {
        Captain *c = show.zones[z].captain;
        if (c == NULL || !c->alive || c->radio_port == 0) {
            continue;
        }
        for (int f = 0; f < show.n_followers; f++) {
            int i = z * show.n_followers + f;
            if (show.awaiting[i] && now_ms() - show.takeover_at[z] > PERFORMER_LOST_MS) {
                show.awaiting[i] = 0;
                show.slot_taken[i] = 0;            /* its performer never came back */
                fprintf(stderr, "center: zone %d slot %d: no orphan came back, it is free\n", z, f);
            }
            if (!show.slot_taken[i]) {
                *cap = c;
                return z * show.n_followers + f;
            }
        }
    }
    return -1;
}

/* Hand slot i of cap to the performer on c: ADOPT to the captain first, then REHOME. Called
 * without show.lock (both are sends). */
static void give_slot(chan_t *c, Captain *cap, int i, const char *host, int port)
{
    int z = i / show.n_followers, f = i % show.n_followers;
    char msg[128];
    int len = snprintf(msg, sizeof(msg), "ADOPT %d", f);
    captain_send(cap, msg, (size_t)len);
    len = snprintf(msg, sizeof(msg), "REHOME %d %d %s %d", z, f, host[0] ? host : "127.0.0.1", port);
    chan_send(c, msg, (size_t)len);
}

/* JOIN: a slot now, or wait as a spare until one frees up (LOST) or the show ends. */
static void join(chan_t *c)
{
    pthread_mutex_lock(&show.lock);
    for (;;) {
        if (show.stop || show.closing) {           /* the show is over: no slot will come */
            show.landed++;
            pthread_mutex_unlock(&show.lock);
            chan_send(c, "LAND -1", 7);
            return;
        }
        Captain *cap = NULL;
        int i = free_slot(&cap);
        if (i >= 0) {
            show.slot_taken[i] = 1;
            show.joined++;
            char host[64];
            snprintf(host, sizeof(host), "%s", cap->host);   /* SETUP of the captain: copy */
            int port = cap->radio_port;
            pthread_cond_broadcast(&show.changed);  /* the show may be waiting for full slots */
            pthread_mutex_unlock(&show.lock);
            give_slot(c, cap, i, host, port);
            fprintf(stderr, "center: a performer flies zone %d slot %d\n",
                    i / show.n_followers, i % show.n_followers);
            return;
        }
        /* A spare: sleep until something changes (a LOST, a new captain, the end). */
        struct timespec until = deadline_in(SPARE_LOOK_MS);
        pthread_cond_timedwait(&show.changed, &show.lock, &until);

        /* Is the spare still there? (A dead one must not get a slot.) Look without the lock. */
        pthread_mutex_unlock(&show.lock);
        char buf[MAX_LINE];
        ssize_t r = chan_recv(c, buf, sizeof(buf), 0);
        pthread_mutex_lock(&show.lock);
        if (r == CHAN_CLOSED) {
            pthread_mutex_unlock(&show.lock);
            return;
        }
    }
}

/* ORPHANED <f> <leader> <last_beat>: back to whoever flies zone leader now, or LAND. */
static void orphaned(chan_t *c, const char *line)
{
    int f, leader, last;
    char extra;
    if (sscanf(line, "ORPHANED %d %d %d %c", &f, &leader, &last, &extra) != 3 ||
        f < 0 || f >= show.n_followers || leader < 0 || leader >= show.n_zones) {
        fprintf(stderr, "center: bad line \"%s\": dropped\n", line);
        return;
    }
    int i = leader * show.n_followers + f;
    pthread_mutex_lock(&show.lock);
    Captain *cap = show.zones[leader].captain;
    show.awaiting[i] = 0;                          /* it came back (or lands): no longer kept */
    if (cap != NULL && cap->alive && cap->radio_port > 0 && !show.stop && !show.closing) {
        show.slot_taken[i] = 1;
        show.rehomed++;
        char host[64];
        snprintf(host, sizeof(host), "%s", cap->host);
        int port = cap->radio_port;
        pthread_mutex_unlock(&show.lock);
        give_slot(c, cap, i, host, port);
        fprintf(stderr, "center: orphan of zone %d slot %d rehomed\n", leader, f);
        return;
    }
    show.slot_taken[i] = 0;                        /* no captain for it: the slot is free */
    show.landed++;
    pthread_mutex_unlock(&show.lock);
    char msg[32];
    int len = snprintf(msg, sizeof(msg), "LAND %d", f);
    chan_send(c, msg, (size_t)len);
    fprintf(stderr, "center: orphan of zone %d slot %d lands\n", leader, f);
}

void performer_session(chan_t *c, const char *first)
{
    if (strcmp(first, "JOIN") == 0) {
        join(c);
    } else {
        orphaned(c, first);
    }
    chan_close(c);                                 /* one answer, then the connection is over */
}
