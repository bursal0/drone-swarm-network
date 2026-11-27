/* swarmctl — send one operator command to the center (PROTOCOL.md 3.5 and 7).
 *
 *   swarmctl --center ADDR <command> [arg]      e.g.  swarmctl --center fifo:/tmp/s.fifo tempo 240
 *
 * Prints the center's answer line. Exit status: 0 on OK, 1 on ERR, 2 when the center cannot be
 * reached (or does not answer).
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "chan.h"
#include "swarm.h"

#define ANSWER_MS 3000

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);             /* a closed peer: EPIPE, not death */
    if (argc < 4 || strcmp(argv[1], "--center") != 0) {
        fprintf(stderr, "usage: swarmctl --center ADDR <command> [arg]\n");
        return 2;
    }
    char cmd[MAX_LINE] = "";                     /* the rest of the words, joined by spaces */
    for (int i = 3; i < argc; i++) {
        if (strlen(cmd) + strlen(argv[i]) + 2 > sizeof(cmd)) {
            fprintf(stderr, "swarmctl: command too long\n");
            return 2;
        }
        if (i > 3) strcat(cmd, " ");
        strcat(cmd, argv[i]);
    }

    chan_t *c = chan_open(argv[2], CHAN_BOTH);
    if (c == NULL) {
        fprintf(stderr, "swarmctl: cannot reach the center at %s\n", argv[2]);
        return 2;
    }
    char line[MAX_LINE];
    ssize_t n = -1;
    if (chan_send(c, "OPERATE", 7) >= 0 && chan_send(c, cmd, strlen(cmd)) >= 0) {
        n = chan_recv(c, line, sizeof(line), ANSWER_MS);
    }
    chan_close(c);
    if (n < 0) {
        fprintf(stderr, "swarmctl: no answer from the center\n");
        return 2;
    }
    printf("%s\n", line);
    return strncmp(line, "OK", 2) == 0 ? 0 : 1;
}
