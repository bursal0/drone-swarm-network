/* clients.c — the door of the center: accept connections and find out who each one is.
 *
 * The accept thread takes each new connection and gives it a thread of its own, so one slow or
 * silent client never keeps the others waiting. That thread reads the first line (PROTOCOL.md 3.1)
 * and becomes a captain, viewer or operator session.
 */
#include "center.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIRST_LINE_MS 3000      /* a client must say who it is within this long */

/* The thread of one connection. */
static void *client_thread(void *arg)
{
    chan_t *c = arg;
    char line[MAX_LINE];
    ssize_t n = chan_recv(c, line, sizeof(line), FIRST_LINE_MS);

    if (n >= 0 && strncmp(line, "HELLO ", 6) == 0) {
        captain_session(c, line);              /* returns when the captain is gone; closes c */
    } else if (n >= 0 && strcmp(line, "WATCH") == 0) {
        watch_session(c);                      /* returns after the finished frame; closes c */
    } else if (n >= 0 && strcmp(line, "OPERATE") == 0) {
        operator_session(c);                   /* returns when swarmctl hangs up; closes c */
    } else if (n >= 0 && (strcmp(line, "JOIN") == 0 || strncmp(line, "ORPHANED ", 9) == 0)) {
        performer_session(c, line);            /* answers REHOME or LAND (maybe later); closes c */
    } else {
        if (n >= 0) {
            fprintf(stderr, "center: unknown first line \"%s\": closing\n", line);
        }
        chan_close(c);                         /* silent, gone, or not one of ours */
    }

    pthread_mutex_lock(&show.lock);            /* one thread fewer: main may be waiting for 0 */
    show.threads--;
    pthread_cond_broadcast(&show.changed);
    pthread_mutex_unlock(&show.lock);
    return NULL;
}

void *accept_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&show.lock);
        int stop = show.stop;
        pthread_mutex_unlock(&show.lock);
        if (stop) {
            break;
        }

        /* Wait at most 200 ms, so we notice stop soon even when nobody connects. */
        chan_t *c = chan_accept(show.listen, 200);
        if (c == NULL) {
            continue;
        }

        pthread_mutex_lock(&show.lock);
        show.threads++;
        pthread_mutex_unlock(&show.lock);

        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, c) != 0) {
            fprintf(stderr, "center: cannot start a thread for a new connection\n");
            chan_close(c);
            pthread_mutex_lock(&show.lock);
            show.threads--;
            pthread_mutex_unlock(&show.lock);
            continue;
        }
        pthread_detach(tid);                   /* it ends by itself; main counts show.threads */
    }
    return NULL;
}
