/* util.c — small helpers several programs share. */
#include "util.h"

long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

struct timespec deadline_in(int ms)
{
    struct timespec t;
    if (ms < 0) {
        ms = 0;                               /* already past: "now" */
    }
    clock_gettime(CLOCK_REALTIME, &t);        /* pthread_cond_timedwait counts on this clock */
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {           /* carry whole seconds over */
        t.tv_sec++;
        t.tv_nsec -= 1000000000L;
    }
    return t;
}
