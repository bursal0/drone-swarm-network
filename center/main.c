/* main.c — the center: start-up and shut-down.
 *
 *   center --listen ADDR --score FILE [--captains N] [--followers M] [--bus shm:NAME]
 *          [--record file:PATH] [--tempo BPM] [--wait SEC]
 *
 * main() reads the command line and the score, opens the listening channel, the bus and the
 * recording, starts the threads, waits until the show is over, closes everything and prints the
 * RESULT line (PROTOCOL.md Sections 5 and 7).
 */
#include "center.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Show show = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .changed = PTHREAD_COND_INITIALIZER,
};

static void usage(void)
{
    fprintf(stderr, "usage: center --listen ADDR --score FILE [--captains N] [--followers M]\n"
                    "              [--bus shm:NAME] [--record file:PATH] [--tempo BPM] [--wait SEC]\n");
    exit(2);
}

/* s as a whole number in min..max. 0 on success, -1 if s is not one. */
static int parse_int(const char *s, int min, int max, int *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno != 0 || v < min || v > max) {
        return -1;
    }
    *out = (int)v;
    return 0;
}

static void parse_args(int argc, char **argv, Options *o)
{
    o->captains = 2;                    /* the defaults of PROTOCOL.md Section 7 */
    o->followers = 8;
    o->tempo = -1;
    o->wait_sec = 10;

    for (int i = 1; i < argc; i += 2) {    /* an option and its value */
        const char *opt = argv[i];
        const char *val = i + 1 < argc ? argv[i + 1] : NULL;   /* every option takes a value */
        if (val == NULL) {
            fprintf(stderr, "center: %s needs a value\n", opt);
            usage();
        }
        int bad = 0;
        if (strcmp(opt, "--listen") == 0) {
            o->listen = val;
        } else if (strcmp(opt, "--score") == 0) {
            o->score = val;
        } else if (strcmp(opt, "--bus") == 0) {
            o->bus = val;
        } else if (strcmp(opt, "--record") == 0) {
            o->record = val;
        } else if (strcmp(opt, "--captains") == 0) {
            bad = parse_int(val, 1, MAX_CAPTAINS, &o->captains);
        } else if (strcmp(opt, "--followers") == 0) {
            bad = parse_int(val, 1, MAX_FOLLOWERS, &o->followers);
        } else if (strcmp(opt, "--tempo") == 0) {
            bad = parse_int(val, 0, 600, &o->tempo);
        } else if (strcmp(opt, "--wait") == 0) {
            bad = parse_int(val, 0, 3600, &o->wait_sec);
        } else {
            fprintf(stderr, "center: unknown option %s\n", opt);
            usage();
        }
        if (bad) {
            fprintf(stderr, "center: bad value for %s: %s\n", opt, val);
            usage();
        }
    }
    if (o->listen == NULL || o->score == NULL) {
        usage();
    }
}

/* SIGINT (Ctrl-C) and SIGTERM end the show cleanly. They are blocked in every thread, so the
 * kernel keeps them pending until this thread takes them with sigwait(). Here they are ordinary
 * events: no async-signal-safety limits, and we may take the lock. */
static void *signal_thread(void *arg)
{
    sigset_t *set = arg;
    for (;;) {
        int sig;
        if (sigwait(set, &sig) != 0) {
            continue;
        }
        fprintf(stderr, "center: %s: ending the show\n", sig == SIGINT ? "SIGINT" : "SIGTERM");
        pthread_mutex_lock(&show.lock);
        show.stop = 1;
        pthread_cond_broadcast(&show.changed);
        pthread_mutex_unlock(&show.lock);
    }
    return NULL;
}

/* Wait until every connection thread has ended, at most ms milliseconds. */
static void wait_for_threads(int ms)
{
    struct timespec until = deadline_in(ms);
    pthread_mutex_lock(&show.lock);
    while (show.threads > 0) {
        if (pthread_cond_timedwait(&show.changed, &show.lock, &until) != 0) {
            break;                      /* the time is up */
        }
    }
    pthread_mutex_unlock(&show.lock);
}

/* Close what main() opened; safe to call with some of them never opened (chan_close(NULL)). */
static void close_channels(void)
{
    chan_close(show.listen);            /* removes the control FIFO */
    chan_close(show.bus);               /* removes the shared memory object */
    chan_close(show.record);
    show.listen = show.bus = show.record = NULL;
}

int main(int argc, char **argv)
{
    /* 0) A write to a FIFO whose reader is gone must fail with EPIPE, never kill us. chan.c
     *    blocks SIGPIPE in the writing thread, which is enough on Linux, where the signal goes to
     *    that thread; some systems (macOS) send it to the whole process. Ignore it outright. */
    signal(SIGPIPE, SIG_IGN);

    /* 1) The inputs. */
    parse_args(argc, argv, &show.opt);
    if (score_load(show.opt.score, &show.score) != 0) {
        return 2;
    }
    if (show.score.image[0] != '\0' && image_load(show.score.image, &show.image) == 0) {
        show.have_image = 1;            /* without it, "mosaic" sections just hold */
    }
    show.tempo = show.opt.tempo >= 0 ? show.opt.tempo : show.score.tempo;
    show.n_zones = show.opt.captains;
    show.n_followers = show.opt.followers;
    show.beat = -1;
    if (layout_stage() != 0) {
        return 2;
    }

    /* 2) Block SIGINT and SIGTERM now, before any thread exists: every thread created later
     *    inherits this mask, so only signal_thread ever receives them. */
    static sigset_t stop_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    /* A program started in the background by a script inherits SIGINT as "ignored", and an
     * ignored signal is thrown away: sigwait() would never see it. So make them normal first. */
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    pthread_sigmask(SIG_BLOCK, &stop_signals, NULL);

    /* 3) Open the address, the bus and the recording at once (PROTOCOL.md Section 5.1). */
    show.listen = chan_listen(show.opt.listen);
    if (show.listen == NULL) {
        fprintf(stderr, "center: cannot listen on %s: %s\n", show.opt.listen, strerror(errno));
        return 2;
    }
    if (show.opt.bus != NULL && (show.bus = chan_open(show.opt.bus, CHAN_SEND)) == NULL) {
        fprintf(stderr, "center: cannot open the bus %s: %s\n", show.opt.bus, strerror(errno));
        close_channels();
        return 2;
    }
    if (show.opt.record != NULL && (show.record = chan_open(show.opt.record, CHAN_SEND)) == NULL) {
        fprintf(stderr, "center: cannot open the recording %s: %s\n", show.opt.record, strerror(errno));
        close_channels();
        return 2;
    }

    /* 4) The threads. The signal thread is detached: it waits in sigwait() for the whole life of
     *    the process and simply ends with it. */
    pthread_t sig_tid;
    pthread_create(&sig_tid, NULL, signal_thread, &stop_signals);
    pthread_detach(sig_tid);
    planner_start();
    pthread_t accept_tid;
    pthread_create(&accept_tid, NULL, accept_thread, NULL);

    fprintf(stderr, "center: listening on %s, %d zones of %d drones, %d beats at %d bpm\n",
            show.opt.listen, show.opt.captains, show.opt.followers, show.score.last_beat + 1,
            show.tempo);

    /* 5) The show itself, in this thread. When it returns, everyone must know it is over. */
    run_show();
    pthread_mutex_lock(&show.lock);
    show.stop = 1;
    pthread_cond_broadcast(&show.changed);
    pthread_mutex_unlock(&show.lock);

    /* 6) The end: no new connections; SHUTDOWN to every captain; let them hang up. */
    pthread_join(accept_tid, NULL);
    captains_shutdown();
    wait_for_threads(1500);             /* a captain that got SHUTDOWN exits at once ...     */
    pthread_mutex_lock(&show.lock);
    show.closing = 1;                   /* ... the others (frozen, stuck) we hang up on      */
    pthread_cond_broadcast(&show.changed);
    pthread_mutex_unlock(&show.lock);
    wait_for_threads(2000);
    planner_stop();                     /* after the sessions: nobody submits any more */

    /* 7) Close everything and report. */
    close_channels();
    pthread_mutex_lock(&show.lock);
    int beats = show.beats_flown, collisions = show.collisions, speed = show.speed_violations;
    int late = show.late, dead = show.dead, takeovers = show.takeovers;
    int lost = show.lost, joined = show.joined, rehomed = show.rehomed, landed = show.landed;
    int still_running = show.threads;
    pthread_mutex_unlock(&show.lock);
    if (still_running == 0) {
        captains_free();                /* nobody can touch a Captain any more */
    }
    printf("RESULT beats=%d drones=%d collisions=%d speed_violations=%d late=%d dead=%d "
           "takeovers=%d lost=%d joined=%d rehomed=%d landed=%d\n",
           beats, show.n_zones * show.n_followers, collisions, speed, late, dead, takeovers,
           lost, joined, rehomed, landed);
    fflush(stdout);
    return collisions == 0 && speed == 0 ? 0 : 1;     /* PROTOCOL.md 7 */
}
