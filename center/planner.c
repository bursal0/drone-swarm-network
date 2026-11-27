/* planner.c — the center's planner: PLAN_REQ through a bounded work queue (PROTOCOL.md 3.2).
 *
 * A captain's connection thread only puts a request in the queue (planner_submit) and goes back to
 * reading; when the queue is full the captain gets BUSY and asks again later. PLANNERS worker
 * threads take requests out, "think" (planning stands for a slow model), and answer PLAN.
 *
 * Locks: the queue has its own lock, q_lock. It is never held together with show.lock or a
 * send_lock: a worker takes a job, lets q_lock go, then reads the zone under show.lock, lets that
 * go, and only then sends. So no lock order can be broken and no deadlock is possible.
 */
#include "center.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLANNERS        2       /* worker threads                                   */
#define QUEUE_CAP       4       /* requests that may wait; one more gets BUSY       */
#define THINK_MS       40       /* how long a plan "takes"                          */
#define RETRY_MS      100       /* what BUSY tells the captain                      */
#define MAX_KEYFRAMES 512       /* keep a plan message a few kilobytes              */
#define PLAN_TEXT_MAX (32 + MAX_KEYFRAMES * 24)

typedef struct {
    Captain *cap;               /* captains are never freed during the show: safe to keep */
    int      req;
    char     section[32];
} Job;

static Job             queue[QUEUE_CAP];    /* a ring: head is the oldest, count how many wait */
static int             q_head, q_count, q_stop;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  q_nonempty = PTHREAD_COND_INITIALIZER;
static pthread_t       workers[PLANNERS];

/* ------------------------------------------------------------------------- the queue */

/* Called by a captain's connection thread. Never waits: a full queue is answered with BUSY. */
void planner_submit(Captain *cap, int req, const char *section)
{
    pthread_mutex_lock(&q_lock);
    int full = q_count == QUEUE_CAP || q_stop;
    if (!full) {
        Job *j = &queue[(q_head + q_count) % QUEUE_CAP];
        j->cap = cap;
        j->req = req;
        snprintf(j->section, sizeof(j->section), "%s", section);
        q_count++;
        pthread_cond_signal(&q_nonempty);            /* one job: one worker is enough */
    }
    pthread_mutex_unlock(&q_lock);

    if (full) {
        char msg[64];
        int len = snprintf(msg, sizeof(msg), "BUSY %d %d", req, RETRY_MS);
        captain_send(cap, msg, (size_t)len);
    }
}

/* ------------------------------------------------------------------------ the shapes */

/* What a worker knows about the zone, copied under show.lock. */
typedef struct {
    int x0, y0, x1, y1, n, start, end;
    DroneView now[MAX_FOLLOWERS];
} Ctx;

typedef struct { int beat, f, x, y, color; } Key;

/* Formations in rows. The columns used are every xstep-th column of the STAGE (x % xstep == 0),
 * not of the zone, so the pattern runs on evenly across zone borders. */
/* Drone i of the zone, in `rows` rows: its row, and its column x, spread evenly along that row. */
static void grid_cell(const Ctx *c, int i, int rows, int xstep, int *ox, int *orow)
{
    int per = (c->n + rows - 1) / rows;                    /* drones per row (the last: fewer) */
    int r = i / per, k = i % per;
    int count = c->n - r * per < per ? c->n - r * per : per;
    int first = (c->x0 + xstep - 1) / xstep * xstep;
    int cols = (c->x1 - first) / xstep + 1;
    if (cols < 1) cols = 1;
    int idx = (2 * k + 1) * cols / (2 * count);           /* the middle of its share of the row */
    if (idx >= cols) idx = cols - 1;
    *ox = first + idx * xstep;
    if (*ox > c->x1) *ox = c->x1;
    *orow = r;
}

/* hold (and any theme we do not know): no keyframes at all. A drone without a keyframe keeps its
 * last target (PROTOCOL.md 3.2), so it stays where the previous section put it. */
static int hold(const Ctx *c, Key *k)
{
    (void)c;
    (void)k;
    return 0;
}

/* dawn: the drones rise in rows, from red low down through orange to yellow high up. A keyframe is a
 * target from its beat on (PROTOCOL.md 3.2), so the three levels start at 0, 1/3 and 2/3 of the
 * section: each has time to be reached before the next one (or the next section) begins. */
static int dawn(const Ctx *c, Key *k)
{
    int len = c->end - c->start + 1;
    int first = (c->x0 + 1) / 2 * 2;                   /* even stage columns: 2 apart */
    int cols = (c->x1 - first) / 2 + 1;
    if (cols < 1) cols = 1;
    if (cols > c->n) cols = c->n;
    int rows = (c->n + cols - 1) / cols;
    int block = (rows - 1) * 2;                        /* the height of the block of rows */
    /* Row 0 is the BOTTOM row, as in the first layout of the drones (center: layout_stage), so
     * rising is the whole block moving up: no drone has to cross the others. */
    int low = c->y1, high = c->y0 + 3 + block;
    if (high > low) high = low;
    int beats[3]  = {c->start, c->start + len / 3, c->start + 2 * len / 3};
    int levels[3] = {low - (low - high) / 3, low - 2 * (low - high) / 3, high};  /* bottom row */
    int colors[3] = {1, 2, 4};          /* red, orange, yellow */
    int m = 0;
    for (int s = 0; s < 3; s++)
        for (int i = 0; i < c->n && m < MAX_KEYFRAMES; i++) {
            int row = i / cols, in_row = c->n - row * cols < cols ? c->n - row * cols : cols;
            int x = first + ((cols - in_row) / 2 + i % cols) * 2;   /* a short last row: centred */
            int y = levels[s] - row * 2;
            if (x > c->x1) x = c->x1;
            if (y < c->y0) y = c->y0;
            k[m++] = (Key){beats[s], i, x, y, colors[s]};
        }
    return m;
}

/* waves: the drones stand in rows, side by side, and every row rolls as the same sine wave running
 * to the right: so each row is one wavy line.
 * - The wave's height depends on the stage column x, not on the drone: the wave runs on from one
 *   zone into the next, and the drones of one column move together (rows 5 apart, amplitude 2:
 *   they never meet).
 * - Rows sit on one grid for the whole stage: the bottom row at 2/3 of the height, the next 5
 *   higher, ... A zone uses as many rows as its width needs (zones are not equally wide: see
 *   layout_stage), with its drones shared evenly between them, so rows of neighbouring zones join.
 * - The first drones go in the BOTTOM row, as in dawn, so no drone has to cross the others.
 * - A keyframe every 2 beats: between two of them the wave moves at most 2 cells, as fast as a
 *   drone may fly. */
static int waves(const Ctx *c, Key *k)
{
    int w = c->x1 - c->x0 + 1, h = c->y1 - c->y0 + 1;
    int rows = (c->n + w - 1) / w;
    int amp = 2, gap = 5;
    int bottom = c->y0 + 2 * h / 3;
    while (rows > 1 && bottom - (rows - 1) * gap - amp < c->y0 && gap > 2) gap--;  /* tighter */
    if (gap < 2 * amp + 1) amp = (gap - 1) / 2;
    if (bottom - (rows - 1) * gap - amp < c->y0) bottom = c->y0 + amp + (rows - 1) * gap;
    if (bottom + amp > c->y1) bottom = c->y1 - amp;
    int step = 2;
    while (((c->end - c->start) / step + 1) * c->n > MAX_KEYFRAMES) step++;
    int m = 0;
    for (int b = c->start; b <= c->end; b += step) {
        double t = (b - c->start) * 0.5;                   /* the wave moves on with the beats */
        for (int i = 0; i < c->n && m < MAX_KEYFRAMES; i++) {
            int x, row;
            grid_cell(c, i, rows, 1, &x, &row);
            int y = bottom - row * gap + (int)lround(amp * sin(x * 0.45 - t));
            if (y > c->y1) y = c->y1;
            if (y < c->y0) y = c->y0;
            k[m++] = (Key){b, i, x, y, 9 + (row + b / step) % 3};   /* blues, rippling */
        }
    }
    return m;
}

/* mosaic: each drone flies to a non-empty pixel of the image in the zone, in its color. With more
 * pixels than drones, every k-th pixel is taken. Pixels and drones are then paired shortest pair
 * first: the closest (drone, pixel) of all, then the closest of what is left, ... so drones do not
 * cross the whole zone past each other and jam. Drones left without a pixel park at the bottom
 * of the zone with their light off (color 0), out of the picture. */
typedef struct { int d, drone, pixel; } Pair;

static int by_distance(const void *a, const void *b)
{
    return ((const Pair *)a)->d - ((const Pair *)b)->d;
}

static int mosaic(const Ctx *c, Key *k)
{
    int cnt = 0;
    for (int y = c->y0; y <= c->y1; y++)
        for (int x = c->x0; x <= c->x1; x++)
            if (image_at(&show.image, x, y) > 0) cnt++;
    if (cnt == 0) return hold(c, k);

    int take = cnt < c->n ? cnt : c->n;
    int px[MAX_FOLLOWERS], py[MAX_FOLLOWERS], np = 0, seen = 0;
    for (int y = c->y0; y <= c->y1 && np < take; y++)          /* the pixels we will fill */
        for (int x = c->x0; x <= c->x1 && np < take; x++) {
            if (image_at(&show.image, x, y) == 0) continue;
            if (seen++ != np * cnt / take) continue;              /* evenly spread */
            px[np] = x;
            py[np] = y;
            np++;
        }

    static __thread Pair pairs[MAX_FOLLOWERS * MAX_FOLLOWERS];
    int npairs = 0;
    for (int i = 0; i < c->n; i++)
        for (int j = 0; j < np; j++) {
            int ddx = abs(c->now[i].x - px[j]), ddy = abs(c->now[i].y - py[j]);
            pairs[npairs++] = (Pair){ddx > ddy ? ddx : ddy, i, j};   /* beats to get there */
        }
    qsort(pairs, (size_t)npairs, sizeof(Pair), by_distance);

    int drone_used[MAX_FOLLOWERS] = {0}, pixel_used[MAX_FOLLOWERS] = {0}, m = 0;
    for (int p = 0; p < npairs && m < np; p++) {
        Pair *q = &pairs[p];
        if (drone_used[q->drone] || pixel_used[q->pixel]) continue;
        drone_used[q->drone] = pixel_used[q->pixel] = 1;
        k[m++] = (Key){c->start, q->drone, px[q->pixel], py[q->pixel],
                       image_at(&show.image, px[q->pixel], py[q->pixel])};
    }
    /* Drones left without a pixel park out of the picture: along the bottom of the zone (every
     * other cell, upward if the row is full, never on a pixel of the image), with their light
     * off (color 0). Left to right in the order they stand, so their paths do not cross. */
    int spare[MAX_FOLLOWERS], ns = 0;
    for (int i = 0; i < c->n; i++)
        if (!drone_used[i]) spare[ns++] = i;
    for (int a = 1; a < ns; a++)                          /* by x: insertion sort, a few drones */
        for (int b = a; b > 0 && c->now[spare[b]].x < c->now[spare[b - 1]].x; b--) {
            int t = spare[b]; spare[b] = spare[b - 1]; spare[b - 1] = t;
        }
    int s = 0;
    for (int y = c->y1; y >= c->y0 && s < ns; y -= 2)
        for (int x = c->x0 + (c->x0 % 2); x <= c->x1 && s < ns; x += 2)
            if (image_at(&show.image, x, y) == 0) k[m++] = (Key){c->start, spare[s++], x, y, 0};
    for (; s < ns; s++)                                   /* no room at all: stay, light off */
        k[m++] = (Key){c->start, spare[s], c->now[spare[s]].x, c->now[spare[s]].y, 0};
    return m;
}

/* ------------------------------------------------------------------------- the workers */

static void plan_one(const Job *j)
{
    Ctx c;
    char theme[32] = "";
    int z;

    pthread_mutex_lock(&show.lock);                   /* copy what we need, then let go */
    z = j->cap->zone;
    if (z >= 0 && j->cap->alive) {
        Zone *zn = &show.zones[z];
        c = (Ctx){zn->x0, zn->y0, zn->x1, zn->y1, show.n_followers, 0, 0, {{0}}};
        memcpy(c.now, &show.drones[z * show.n_followers], sizeof(DroneView) * c.n);
    }
    pthread_mutex_unlock(&show.lock);
    if (z < 0) {
        return;                                       /* a standby, or dead: nothing to plan */
    }
    for (int s = 0; s < show.score.n_sections; s++)   /* the score is SETUP: no lock needed */
        if (strcmp(show.score.sections[s].name, j->section) == 0) {
            c.start = show.score.sections[s].start;
            c.end = show.score.sections[s].end;
            snprintf(theme, sizeof(theme), "%s", show.score.sections[s].theme);
        }

    static __thread Key keys[MAX_KEYFRAMES + MAX_FOLLOWERS];   /* one per worker thread */
    int k = 0;
    if (theme[0] == '\0')                     k = 0;           /* no such section */
    else if (strcmp(theme, "dawn") == 0)      k = dawn(&c, keys);
    else if (strcmp(theme, "waves") == 0)     k = waves(&c, keys);
    else if (strcmp(theme, "mosaic") == 0)    k = show.have_image ? mosaic(&c, keys) : hold(&c, keys);
    else                                      k = hold(&c, keys);   /* unknown theme */

    char *text = malloc(PLAN_TEXT_MAX + MAX_FOLLOWERS * 24);
    if (text == NULL) return;
    int len = snprintf(text, 64, "PLAN %d %d\n", j->req, k);
    for (int i = 0; i < k; i++)
        len += snprintf(text + len, 32, "%d %d %d %d %d\n",
                        keys[i].beat, keys[i].f, keys[i].x, keys[i].y, keys[i].color);
    captain_send(j->cap, text, (size_t)len);          /* one message: nothing slips in between */
    free(text);
}

static void *worker(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&q_lock);
        while (q_count == 0 && !q_stop) {
            pthread_cond_wait(&q_nonempty, &q_lock);
        }
        if (q_stop) {
            pthread_mutex_unlock(&q_lock);
            return NULL;
        }
        Job j = queue[q_head];
        q_head = (q_head + 1) % QUEUE_CAP;
        q_count--;
        pthread_mutex_unlock(&q_lock);

        usleep(THINK_MS * 1000);                      /* the "model" thinks, without any lock */
        plan_one(&j);
    }
}

void planner_start(void)
{
    for (int i = 0; i < PLANNERS; i++) {
        pthread_create(&workers[i], NULL, worker, NULL);
    }
}

/* Wake the workers, let them finish the plan they are on, and wait for them. */
void planner_stop(void)
{
    pthread_mutex_lock(&q_lock);
    q_stop = 1;
    pthread_cond_broadcast(&q_nonempty);
    pthread_mutex_unlock(&q_lock);
    for (int i = 0; i < PLANNERS; i++) {
        pthread_join(workers[i], NULL);
    }
}
