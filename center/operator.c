/* operator.c — OPERATE: commands from swarmctl (PROTOCOL.md 3.5). One answer line per command.
 *
 * Every command only changes a LIVE field under show.lock and broadcasts show.changed: the beat
 * thread, asleep in a condvar wait, wakes and sees it (pause, tempo, stop). KILL sends CRASH
 * outside the lock, as every send does.
 */
#include "center.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static void answer(chan_t *c, const char *text)
{
    chan_send(c, text, strlen(text));
}

static void command(chan_t *c, const char *line)
{
    char word[16], out[160], extra;
    int arg;
    int have_arg = sscanf(line, "%15s %d %c", word, &arg, &extra);
    if (have_arg < 1) {
        answer(c, "ERR empty command");
        return;
    }

    if (strcasecmp(word, "STATUS") == 0 && have_arg == 1) {
        pthread_mutex_lock(&show.lock);
        int alive = 0, standby = 0;
        for (Captain *cap = show.captains; cap != NULL; cap = cap->next) {
            if (cap->alive && cap->zone >= 0) alive++;
            else if (cap->alive) standby++;
        }
        snprintf(out, sizeof(out), "OK beat=%d last_beat=%d captains=%d standby=%d paused=%d tempo=%d",
                 show.beat, show.score.last_beat, alive, standby, show.paused, show.tempo);
        pthread_mutex_unlock(&show.lock);
        answer(c, out);
    } else if ((strcasecmp(word, "PAUSE") == 0 || strcasecmp(word, "RESUME") == 0) && have_arg == 1) {
        int pause = strcasecmp(word, "PAUSE") == 0;
        pthread_mutex_lock(&show.lock);
        show.paused = pause;
        pthread_cond_broadcast(&show.changed);
        pthread_mutex_unlock(&show.lock);
        answer(c, pause ? "OK paused" : "OK resumed");
    } else if (strcasecmp(word, "TEMPO") == 0 && have_arg == 2) {
        if (arg < 0 || arg > 600) {
            answer(c, "ERR tempo must be 0..600");
            return;
        }
        pthread_mutex_lock(&show.lock);
        show.tempo = arg;
        pthread_cond_broadcast(&show.changed);
        pthread_mutex_unlock(&show.lock);
        snprintf(out, sizeof(out), "OK tempo=%d", arg);
        answer(c, out);
    } else if (strcasecmp(word, "KILL") == 0 && have_arg == 2) {
        Captain *victim = NULL;
        pthread_mutex_lock(&show.lock);
        if (arg >= 0 && arg < show.n_zones && show.zones[arg].captain != NULL &&
            show.zones[arg].captain->alive) {
            victim = show.zones[arg].captain;       /* never freed during the show: safe */
        }
        pthread_mutex_unlock(&show.lock);
        if (victim == NULL) {
            answer(c, "ERR no live captain in that zone");
            return;
        }
        captain_send(victim, "CRASH", 5);           /* it exits; its session sees the close */
        snprintf(out, sizeof(out), "OK crashed the captain of zone %d", arg);
        answer(c, out);
    } else if (strcasecmp(word, "STOP") == 0 && have_arg == 1) {
        pthread_mutex_lock(&show.lock);
        show.stop = 1;
        pthread_cond_broadcast(&show.changed);
        pthread_mutex_unlock(&show.lock);
        answer(c, "OK stopping");
    } else {
        snprintf(out, sizeof(out), "ERR unknown command: %.100s", line);
        answer(c, out);
    }
}

/* The thread of one OPERATE connection: answer its commands until it hangs up. */
void operator_session(chan_t *c)
{
    char line[MAX_LINE];
    for (;;) {
        ssize_t n = chan_recv(c, line, sizeof(line), 200);
        if (n == CHAN_CLOSED) {
            break;
        }
        pthread_mutex_lock(&show.lock);
        int closing = show.closing;
        pthread_mutex_unlock(&show.lock);
        if (closing) {
            break;
        }
        if (n == CHAN_TOOBIG) {
            answer(c, "ERR line too long");
        } else if (n >= 0) {
            command(c, line);
        }
    }
    chan_close(c);
}
