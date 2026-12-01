/* center.h — what every part of the center shares.
 *
 * The center is one process with several threads (DESIGN.md). They all see one global
 * structure, `show`. Its fields come in two kinds:
 *   - SETUP fields are written once by main() before any other thread starts, and only read
 *     afterwards: they need no lock.
 *   - LIVE fields change while the show runs: a thread reads or writes them only while it holds
 *     show.lock.
 * Rule: never send a message while holding show.lock (a send may take up to 250 ms when the other
 * side is stuck). Build the text under the lock, release it, then send.
 */
#ifndef CENTER_H
#define CENTER_H

#include <pthread.h>

#include "chan.h"
#include "image.h"
#include "score.h"
#include "swarm.h"

/* The command line (PROTOCOL.md Section 7). */
typedef struct {
    const char *listen;     /* --listen ADDR: where captains, viewers and swarmctl reach us     */
    const char *score;      /* --score FILE                                                     */
    int         captains;   /* --captains N: zones in the show (default 2)                      */
    int         followers;  /* --followers M: drones per zone (default 8)                       */
    const char *bus;        /* --bus shm:NAME: the live frames, or NULL                         */
    const char *record;     /* --record file:PATH: the recording, or NULL                       */
    int         tempo;      /* --tempo BPM, or -1: the score's tempo                            */
    int         wait_sec;   /* --wait SEC: start with fewer captains after this long (default 10) */
} Options;

/* One connected captain. Created when it says HELLO, freed only when the center exits, so a
 * pointer to it stays valid for the whole run even after it died. */
typedef struct Captain {
    int              id;         /* 1, 2, 3...: in order of arrival, for the logs            */
    chan_t          *chan;       /* its connection; NULL once closed (under send_lock)       */
    pthread_mutex_t  send_lock;  /* held around every chan_send to it: several threads send  */
    int              radio_port; /* Phase 3: its UDP radio port from HELLO (0: Phase 2 captain) */
    char             host[64];   /* Phase 3: the address its connection comes from (its radio) */
    /* LIVE (show.lock): */
    int              zone;       /* the zone it flies, or -1 while it is a standby           */
    int              alive;      /* 0 once the center declared it dead or it left            */
    long long        last_heard; /* now_ms() of its last line                                */
    struct Captain  *next;       /* the list of every captain, oldest first                  */
} Captain;

/* One zone of the stage: a rectangle, corners included. */
typedef struct {
    int      x0, y0, x1, y1;     /* SETUP                                                   */
    Captain *captain;            /* LIVE: who flies it now, or NULL                          */
    int      ever_flown;         /* LIVE: 1 once a captain had it (its drones exist)          */
} Zone;

typedef struct {
    /* ---- SETUP: written by main() before the threads start, read-only after ---------------- */
    Options  opt;
    Score    score;
    Image    image;
    int      have_image;    /* 1 if the score's image was read                                  */
    int      n_zones;       /* = opt.captains                                                   */
    int      n_followers;   /* = opt.followers                                                  */
    chan_t  *listen;        /* the server channel                                               */
    chan_t  *bus;           /* the stage bus (shm:), or NULL                                     */
    chan_t  *record;        /* the recording (file:), or NULL                                    */

    /* ---- LIVE: only with show.lock held ----------------------------------------------------- */
    pthread_mutex_t lock;
    pthread_cond_t  changed;  /* broadcast whenever a LIVE field changes: wakes whoever waits  */
    int             stop;     /* 1: end the show now (STOP, SIGINT or SIGTERM)                 */
    int             closing;  /* 1: SHUTDOWN was sent and the grace time is over: hang up      */
    int             tempo;    /* beats per minute now (TEMPO changes it)                       */
    int             started;  /* 1 once beat 0 began                                           */
    int             threads;  /* connection threads still running                              */

    Zone            zones[MAX_CAPTAINS];
    DroneView       drones[MAX_DRONES];   /* drone i = zone i / n_followers, slot i % n_followers:
                                             its last known cell, color and state */
    Captain        *captains;             /* every captain that ever said HELLO */
    int             next_captain_id;

    /* the beat now being flown (beat.c) */
    int             beat;                 /* -1 before the show                              */
    int             paused;               /* 1 while an operator paused the show             */
    Captain        *expected[MAX_CAPTAINS]; /* who was sent BEAT <beat>, per zone (or NULL)  */
    int             acked[MAX_CAPTAINS];  /* 1 once that captain said ACK <beat>             */
    uint8_t         slot_taken[MAX_DRONES]; /* Phase 3: 1 while a performer holds the slot   */
    uint8_t         awaiting[MAX_DRONES]; /* Phase 3: taken, but its captain died: its orphan
                                             should come back (ORPHANED) ...                 */
    long long       takeover_at[MAX_CAPTAINS]; /* ... soon after this takeover (now_ms())    */
    DroneView       pending[MAX_DRONES];  /* the POS lines of this beat ...                  */
    uint8_t         got[MAX_DRONES];      /* ... and which drones have one                   */

    int             beats_flown;          /* RESULT counters */
    int             collisions;
    int             speed_violations;
    int             late;
    int             dead;
    int             takeovers;
    int             lost;                 /* Phase 3: LOST messages                          */
    int             joined;               /* Phase 3: JOIN answered with REHOME              */
    int             rehomed;              /* Phase 3: ORPHANED answered with REHOME          */
    int             landed;               /* Phase 3: JOIN or ORPHANED answered with LAND    */
} Show;

extern Show show;             /* the one instance, in main.c */

/* clients.c */
void *accept_thread(void *arg);

/* beat.c */
void run_show(void);                         /* wait for the captains, fly every beat       */
void beat_pos(Captain *cap, int b, int f, int x, int y, int color);  /* show.lock held */
void beat_ack(Captain *cap, int b);                                  /* show.lock held */

/* captains.c */
void captain_send(Captain *cap, const char *text, size_t len);

/* planner.c: PLAN_REQ through a bounded queue served by worker threads */
void planner_start(void);
void planner_submit(Captain *cap, int req, const char *section);   /* never waits; BUSY if full */
void planner_stop(void);

/* viewers.c, operator.c: the WATCH and OPERATE sessions */
void watch_publish(const Frame *f);     /* never waits: newest frame into the viewers' mailbox */
void watch_session(chan_t *c);
void operator_session(chan_t *c);
void performer_session(chan_t *c, const char *first);  /* performers.c: JOIN or ORPHANED */
int  layout_stage(void);                     /* SETUP: zones and the drones' first cells    */
void captain_session(chan_t *c, const char *hello);   /* runs one captain's connection     */
void captains_shutdown(void);                /* SHUTDOWN to every captain still connected   */
void captains_free(void);

#endif
