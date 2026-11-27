/* score.h — the score file: stage size, tempo, image and the sections of the show
 * (PROTOCOL.md Section 2). Read once by the center when it starts.
 */
#ifndef SCORE_H
#define SCORE_H

#include "swarm.h"

#define SCORE_WORD_MAX  32      /* longest section name, theme or mood (with its '\0') */
#define SCORE_PATH_MAX 256      /* longest image path (with its '\0')                  */

typedef struct {
    char name[SCORE_WORD_MAX];  /* "intro"                                  */
    int  start, end;            /* first and last beat, both included       */
    char theme[SCORE_WORD_MAX]; /* "dawn", "waves", "mosaic", ...           */
    char mood[SCORE_WORD_MAX];  /* "calm", "triumphant", ...                */
} Section;

typedef struct {
    int     w, h;                     /* stage size in cells, 1..MAX_STAGE        */
    int     tempo;                    /* beats per minute, 0..600 (0: no waiting) */
    char    image[SCORE_PATH_MAX];    /* the PGM of the "mosaic" section, or ""   */
    Section sections[MAX_SECTIONS];
    int     n_sections;
    int     last_beat;                /* the end of the last section              */
} Score;

/* Read and check a score file. 0 on success; -1 after printing why to stderr. */
int score_load(const char *path, Score *score);

#endif
