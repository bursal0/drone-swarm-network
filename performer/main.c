/* performer — one drone as a process of its own (PROTOCOL.md 3.3, 3.4: Phase 3).
 *
 *   performer --center ADDR
 *
 * Its life:
 *   1. Ask the center for a slot (TCP): JOIN, or ORPHANED after its captain went silent. The
 *      answer is REHOME (fly slot f; your captain's radio is at host:port) or LAND (exit).
 *      A spare waits here, as long as it takes.
 *   2. Fly (UDP): ask the captain NEXT f b. GOTO f g x y c for g >= b: fly there, then ask for
 *      g+1 at once (that question is also the confirmation of the move). WAIT, or no answer:
 *      ask again after RADIO_RETRY_MS. LAND: exit. Duplicates and stale answers are ignored.
 *   3. No answer for ORPHAN_MS, or the radio says the captain is gone: back to 1 with ORPHANED.
 * The center gone too: nobody to fly for, exit.
 *
 * One thread is enough: a performer only ever waits for one thing at a time.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "chan.h"
#include "swarm.h"
#include "util.h"

#define LAND_GRACE_MS 1000      /* just rehomed: a LAND may only mean our ADOPT is not there yet */

/* Step 1: one question to the center, one answer line into line. -1: the center is gone. */
static int ask_center(const char *center, const char *question, char *line, size_t cap)
{
    chan_t *c = chan_open(center, CHAN_BOTH);
    if (c == NULL) {
        return -1;
    }
    ssize_t r = CHAN_CLOSED;
    if (chan_send(c, question, strlen(question)) == 0) {
        do {
            r = chan_recv(c, line, cap, 1000);  /* a spare may wait here for a long time */
        } while (r == CHAN_TIMEOUT);
    }
    chan_close(c);
    return r >= 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);             /* a closed peer: EPIPE, not death */
    if (argc != 3 || strcmp(argv[1], "--center") != 0) {
        fprintf(stderr, "usage: performer --center ADDR\n");
        return 2;
    }
    const char *center = argv[2];
    int f = -1, leader = -1, beat = 0;    /* our slot, its zone, the next beat we ask for */
    int x = -1, y = -1, color = 0;        /* where we are (as the captain told us) */

    for (;;) {
        /* ---- 1. a slot from the center */
        char line[MAX_LINE], question[64];
        if (f < 0) {
            snprintf(question, sizeof(question), "JOIN");
        } else {
            snprintf(question, sizeof(question), "ORPHANED %d %d %d", f, leader, beat - 1);
        }
        if (ask_center(center, question, line, sizeof(line)) != 0) {
            fprintf(stderr, "performer: the center is gone\n");
            return 0;
        }
        char host[64];
        int z, slot, port;
        if (sscanf(line, "REHOME %d %d %63s %d", &z, &slot, host, &port) != 4) {
            if (strncmp(line, "LAND", 4) != 0) {
                fprintf(stderr, "performer: unexpected \"%s\"\n", line);
            }
            return 0;                     /* LAND: there is nothing for us */
        }
        f = slot;
        leader = z;

        /* ---- 2. fly with the captain */
        char raddr[128];
        snprintf(raddr, sizeof(raddr), "udp:%s:%d", host, port);
        chan_t *radio = chan_open(raddr, CHAN_BOTH);
        if (radio == NULL) {
            usleep(RADIO_RETRY_MS * 1000);
            continue;                     /* cannot even open it: an orphan again */
        }
        long long rehomed_at = now_ms(), heard = rehomed_at;
        int orphan = 0;
        while (!orphan) {
            char next[48];
            int len = snprintf(next, sizeof(next), "NEXT %d %d", f, beat);
            chan_send(radio, next, (size_t)len);
            long long asked = now_ms();

            /* Wait for the answer, at most until it is time to ask again. */
            int flew = 0;
            for (;;) {
                long long left = RADIO_RETRY_MS - (now_ms() - asked);
                if (left <= 0) {
                    break;
                }
                ssize_t r = chan_recv(radio, line, sizeof(line), (int)left);
                if (r == CHAN_CLOSED) {
                    orphan = 1;           /* nobody listens at the captain's address */
                    break;
                }
                if (r < 0) {
                    continue;             /* timeout (loop ends) or a too-big datagram */
                }
                int a, g, nx, ny, nc;
                if (sscanf(line, "GOTO %d %d %d %d %d", &a, &g, &nx, &ny, &nc) == 5) {
                    if (a != f || g < beat) {
                        continue;         /* another slot, or old news (a duplicate) */
                    }
                    x = nx;               /* "fly": a drone that is a process just is there */
                    y = ny;
                    color = nc;
                    beat = g + 1;         /* asking for g+1 confirms the move */
                    heard = now_ms();
                    flew = 1;
                    break;
                } else if (sscanf(line, "WAIT %d %d", &a, &g) == 2) {
                    if (a == f) {
                        heard = now_ms(); /* alive, nothing yet: ask again on time */
                    }
                } else if (sscanf(line, "LAND %d", &a) == 1 && a == f) {
                    if (now_ms() - rehomed_at < LAND_GRACE_MS) {
                        continue;         /* the captain may not have our ADOPT yet */
                    }
                    fprintf(stderr, "performer: slot %d of zone %d lands at (%d,%d) in color %d\n",
                            f, leader, x, y, color);
                    chan_close(radio);
                    return 0;
                }
            }
            if (!flew && now_ms() - heard > ORPHAN_MS) {
                orphan = 1;               /* the captain is silent: frozen or dead */
            }
        }
        chan_close(radio);
        fprintf(stderr, "performer: slot %d of zone %d is an orphan\n", f, leader);
        usleep(RADIO_RETRY_MS * 1000);    /* the center may need a moment to see it too */
    }
}
