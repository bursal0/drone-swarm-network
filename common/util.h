/* util.h — small helpers several programs share. */
#ifndef UTIL_H
#define UTIL_H

#include <time.h>

/* Milliseconds on a clock that never jumps (CLOCK_MONOTONIC): for measuring how long things take. */
long long now_ms(void);

/* The wall-clock time ms milliseconds from now, as pthread_cond_timedwait() wants it. */
struct timespec deadline_in(int ms);

#endif
