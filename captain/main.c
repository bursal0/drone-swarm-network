/* captain — flies one zone of drones for the center (PROTOCOL.md 3.2, 4, 5).
 *
 *   captain --center ADDR
 *
 * Two threads:
 *   - main: reads every line from the center and does what it says (ASSIGN/PLACE/THEME, PLAN,
 *     BUSY, BEAT, CRASH, SHUTDOWN); asks for plans and retries after BUSY.
 *   - heartbeat: says HEARTBEAT every HEARTBEAT_MS, whatever main is doing, so the center never
 *     mistakes a busy captain for a dead one.
 * Both send on the same channel, so every send holds send_lock: two messages never interleave.
 *
 * The drones live inside the captain (Phase 2): an array of cells. On every BEAT each drone takes
 * one safe step toward its keyframe: at most MAX_SPEED in x and y, inside the zone, never onto a
 * cell another of our drones holds. The plan is never trusted: every target is clamped first.
 */
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "chan.h"
#include "swarm.h"
#include "util.h"

#define MAX_KEYS   1024         /* keyframes kept per drone */
#define RECV_MS      50         /* main wakes this often to retry plans after BUSY */
#define PLAN_AHEAD    6         /* ask for a section's plan this many beats before it */

typedef struct { int beat, x, y, color; } Key;

static chan_t         *center;
static pthread_mutex_t send_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t stop_lock = PTHREAD_MUTEX_INITIALIZER;
static int             stopping;

/* The zone and its drones. Only the main thread touches these: no lock needed. */
static int zone = -1, x0, y0, x1, y1, n;
static int dx[MAX_FOLLOWERS], dy[MAX_FOLLOWERS], dcolor[MAX_FOLLOWERS];
static int slide[MAX_FOLLOWERS];   /* stuck behind a wall: sliding left (-1) or right (+1) */
static Key keys[MAX_FOLLOWERS][MAX_KEYS];
static int nkeys[MAX_FOLLOWERS];

/* The sections of the score, and where each plan request stands. */
static struct {
    char      name[32];
    int       start, end;       /* its beats                 */
    int       have;             /* the plan arrived          */
    int       asked;            /* a request is on its way   */
    long long retry_at;         /* after BUSY: ask again then */
} sections[MAX_SECTIONS];
static int n_sections, generation;
static int beat_now = -1;      /* the last BEAT we flew */

static void send_text(const char *text, size_t len)
{
    pthread_mutex_lock(&send_lock);
    chan_send(center, text, len);
    pthread_mutex_unlock(&send_lock);
}

static void *heartbeat_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&stop_lock);
        int stop = stopping;
        pthread_mutex_unlock(&stop_lock);
        if (stop) {
            return NULL;
        }
        send_text("HEARTBEAT", 9);
        usleep(HEARTBEAT_MS * 1000);
    }
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ------------------------------------------------------------------------------ plans */

/* A section's plan is asked for PLAN_AHEAD beats before it starts, not all at once at the
 * beginning: the planner then sees where the drones are now, close to where they will be when the
 * section starts. Sections already over are never asked for (a standby taking over mid-show).
 * A request number says which section it is for and which ASSIGN it belongs to, so a late answer
 * from before a new ASSIGN is recognised and dropped. */
static void ask_for_plans(void)
{
    long long now = now_ms();
    for (int s = 0; s < n_sections; s++) {
        if (sections[s].have || sections[s].asked || now < sections[s].retry_at ||
            sections[s].start > beat_now + PLAN_AHEAD || sections[s].end < beat_now) {
            continue;
        }
        char msg[MAX_LINE];
        int len = snprintf(msg, sizeof(msg), "PLAN_REQ %d %s", generation * 100 + s, sections[s].name);
        send_text(msg, (size_t)len);
        sections[s].asked = 1;
    }
}

/* Keep one keyframe (already checked). A newer keyframe for the same beat replaces the old one. */
static void add_key(int f, int beat, int x, int y, int color)
{
    for (int i = 0; i < nkeys[f]; i++) {
        if (keys[f][i].beat == beat) {
            keys[f][i] = (Key){beat, x, y, color};
            return;
        }
    }
    if (nkeys[f] < MAX_KEYS) {
        keys[f][nkeys[f]++] = (Key){beat, x, y, color};
    }
}

/* The target of drone f on beat b: the keyframe with the latest beat <= b; none: stay. */
static void target(int f, int b, int *tx, int *ty, int *tc)
{
    int best = -1;
    *tx = dx[f];
    *ty = dy[f];
    *tc = dcolor[f];
    for (int i = 0; i < nkeys[f]; i++) {
        if (keys[f][i].beat <= b && keys[f][i].beat > best) {
            best = keys[f][i].beat;
            *tx = keys[f][i].x;
            *ty = keys[f][i].y;
            *tc = keys[f][i].color;
        }
    }
}

/* ------------------------------------------------------------------------------ flying */

static int taken(int f, int x, int y)
{
    for (int i = 0; i < n; i++) {
        if (i != f && dx[i] == x && dy[i] == y) {
            return 1;
        }
    }
    return 0;
}

/* How far (x, y) is from the target: beats to get there first, then the straight distance, so
 * of two cells equally many beats away the one more on the way wins. */
static int dist(int x, int y, int tx, int ty)
{
    int ax = abs(x - tx), ay = abs(y - ty);
    return (ax > ay ? ax : ay) * 1000 + ax * ax + ay * ay;
}

/* One beat: every drone takes the best safe step toward its target. Drones move one after the
 * other and each checks the cells as they are now, so no two ever share a cell. The target was
 * clamped into the zone when the plan came: a wrong plan cannot lead a drone out.
 * A drone may find its best cell still taken by a drone that moves later in the same beat (a
 * block of drones rising together). So there are a few passes: in each one, every drone may
 * still improve, to any free cell within MAX_SPEED of where it STARTED the beat. The speed limit
 * holds, and a whole formation moves together instead of bunching up behind its first row. */
#define PASSES 3
static void fly(int b)
{
    static char out[MAX_FOLLOWERS * 40 + 32];
    int sx0[MAX_FOLLOWERS], sy0[MAX_FOLLOWERS];
    for (int f = 0; f < n; f++) { sx0[f] = dx[f]; sy0[f] = dy[f]; }
    for (int pass = 0; pass < PASSES; pass++) {
        int moved = 0;
        for (int f = 0; f < n; f++) {
            int tx, ty, tc;
            target(f, b, &tx, &ty, &tc);
            /* Of the cells within MAX_SPEED of the start (and inside the zone), go to the free one
             * closest to the target, if it is closer than where we are now. Blocked straight
             * ahead, a drone slides around the drone in its way instead of waiting behind it. */
            /* While sliding along a wall, only a cell that is really fewer beats away counts:
             * else the drone would step straight back to the middle of the wall. */
            int scale = slide[f] ? 1000 : 1;
            int bx = dx[f], by = dy[f], best = dist(dx[f], dy[f], tx, ty) / scale;
            for (int sy = -MAX_SPEED; sy <= MAX_SPEED; sy++) {
                for (int sx = -MAX_SPEED; sx <= MAX_SPEED; sx++) {
                    int nx = sx0[f] + sx, ny = sy0[f] + sy;
                    if (nx < x0 || nx > x1 || ny < y0 || ny > y1 || taken(f, nx, ny)) continue;
                    int d = dist(nx, ny, tx, ty) / scale;
                    if (d < best) { best = d; bx = nx; by = ny; }
                }
            }
            if (bx != dx[f] || by != dy[f]) { moved = 1; slide[f] = 0; }
            dx[f] = bx;
            dy[f] = by;
            dcolor[f] = tc;
        }
        if (!moved) break;
    }
    /* A drone that could not get any closer and is not there yet is stuck behind a wall of
     * drones (a whole row of the picture between it and its pixel). It slides along the wall,
     * toward the nearer gap in the row it wants to enter, until a cell closer to the target is
     * free. Sideways only, at most MAX_SPEED: the speed limit holds. */
    for (int f = 0; f < n; f++) {
        int tx, ty, tc;
        target(f, b, &tx, &ty, &tc);
        if (dx[f] != sx0[f] || dy[f] != sy0[f] || (dx[f] == tx && dy[f] == ty)) continue;
        if (slide[f] == 0) {
            int ny = dy[f] + (ty > dy[f]) - (ty < dy[f]), left = 1000, right = 1000;
            for (int x = dx[f]; x >= x0; x--) if (!taken(f, x, ny)) { left = dx[f] - x; break; }
            for (int x = dx[f]; x <= x1; x++) if (!taken(f, x, ny)) { right = x - dx[f]; break; }
            slide[f] = right < left ? 1 : right > left ? -1 : (f % 2 ? 1 : -1);
        }
        for (int tries = 0; tries < 2; tries++, slide[f] = -slide[f]) {   /* a side wall: turn */
            int step;
            for (step = MAX_SPEED; step > 0; step--) {
                int nx = dx[f] + slide[f] * step;
                if (nx >= x0 && nx <= x1 && !taken(f, nx, dy[f])) break;
            }
            if (step > 0) { dx[f] += slide[f] * step; break; }
        }
    }
    int len = 0;
    for (int f = 0; f < n; f++) {
        len += snprintf(out + len, sizeof(out) - len, "POS %d %d %d %d %d\n", b, f, dx[f], dy[f], dcolor[f]);
    }
    len += snprintf(out + len, sizeof(out) - len, "ACK %d", b);
    send_text(out, (size_t)len);            /* the POS lines and the ACK as one message */
}

/* ------------------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);             /* a closed peer: EPIPE, not death */
    const char *addr = NULL;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--center") == 0) addr = argv[i + 1];
        else if (strcmp(argv[i], "--radio") == 0) {
            fprintf(stderr, "captain: --radio is Phase 3\n");
            return 2;
        }
    }
    if (addr == NULL) {
        fprintf(stderr, "usage: captain --center ADDR\n");
        return 2;
    }
    center = chan_open(addr, CHAN_BOTH);
    if (center == NULL) {
        fprintf(stderr, "captain: cannot reach the center at %s\n", addr);
        return 2;
    }
    send_text("HELLO 0", 7);
    pthread_t hb;
    pthread_create(&hb, NULL, heartbeat_thread, NULL);

    char line[MAX_LINE];
    int plan_left = 0, plan_ok = 0;         /* keyframe lines still to come, and keep them? */
    for (;;) {
        ssize_t r = chan_recv(center, line, sizeof(line), RECV_MS);
        if (zone >= 0) {
            ask_for_plans();
        }
        if (r == CHAN_CLOSED) {
            fprintf(stderr, "captain: the center is gone\n");
            break;
        }
        if (r < 0) {
            continue;
        }

        int a, b, c, d, e, f;
        char name[32];
        if (plan_left > 0) {                /* one keyframe line of a PLAN */
            plan_left--;
            if (plan_ok && sscanf(line, "%d %d %d %d %d", &b, &f, &c, &d, &e) == 5 && f >= 0 && f < n) {
                add_key(f, b, clamp(c, x0, x1), clamp(d, y0, y1), clamp(e, 0, NCOLORS - 1));
            }
        } else if (sscanf(line, "ASSIGN %d %d %d %d %d %d", &a, &b, &c, &d, &e, &f) == 6) {
            zone = a; x0 = b; y0 = c; x1 = d; y1 = e;
            n = clamp(f, 0, MAX_FOLLOWERS);
            n_sections = 0;
            generation++;
            memset(nkeys, 0, sizeof(nkeys));
            memset(slide, 0, sizeof(slide));
            fprintf(stderr, "captain: flying zone %d (%d drones)\n", zone, n);
        } else if (sscanf(line, "PLACE %d %d %d %d", &f, &b, &c, &d) == 4) {
            if (f >= 0 && f < n) { dx[f] = b; dy[f] = c; dcolor[f] = d; }
        } else if (sscanf(line, "THEME %31s %d %d", name, &a, &b) == 3) {
            if (n_sections < MAX_SECTIONS) {
                memset(&sections[n_sections], 0, sizeof(sections[0]));
                snprintf(sections[n_sections].name, sizeof(sections[0].name), "%s", name);
                sections[n_sections].start = a;
                sections[n_sections].end = b;
                n_sections++;
            }
        } else if (sscanf(line, "PLAN %d %d", &a, &b) == 2) {
            plan_left = b;
            int s = a % 100;
            plan_ok = a / 100 == generation && s >= 0 && s < n_sections;
            if (plan_ok) sections[s].have = 1;
        } else if (sscanf(line, "BUSY %d %d", &a, &b) == 2) {
            int s = a % 100;
            if (a / 100 == generation && s >= 0 && s < n_sections) {
                sections[s].asked = 0;
                sections[s].retry_at = now_ms() + b;
            }
        } else if (sscanf(line, "BEAT %d", &b) == 1) {
            beat_now = b;
            if (zone >= 0) fly(b);
        } else if (strcmp(line, "CRASH") == 0) {
            _exit(1);                       /* as if the machine died: no goodbye */
        } else if (strcmp(line, "SHUTDOWN") == 0) {
            fprintf(stderr, "captain: shutdown\n");
            break;
        }
    }

    pthread_mutex_lock(&stop_lock);
    stopping = 1;
    pthread_mutex_unlock(&stop_lock);
    pthread_join(hb, NULL);
    chan_close(center);
    return 0;
}
