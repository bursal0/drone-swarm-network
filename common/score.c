/* score.c — read a score file (PROTOCOL.md Section 2).
 *
 *   stage 64 36                         width and height in cells
 *   tempo 120                           beats per minute
 *   image data/images/heart64x36.pgm    the picture of the "mosaic" section
 *   section intro 0 15 dawn calm        name, first beat, last beat, theme, mood
 *
 * One setting per line; '#' starts a comment. A bad file is reported with its line number and
 * rejected: the center must not start a show from a score it does not understand.
 */
#include "score.h"

#include <stdio.h>
#include <string.h>

int score_load(const char *path, Score *score)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        perror(path);
        return -1;
    }

    memset(score, 0, sizeof(*score));
    score->tempo = 120;                 /* used when the score has no "tempo" line */
    int have_stage = 0;
    int ok = 1;
    int line_no = 0;
    char line[512];

    while (ok && fgets(line, sizeof(line), fp) != NULL) {
        line_no++;

        /* A line longer than our buffer has no '\n' in it (unless it is the very last line). */
        if (strchr(line, '\n') == NULL && !feof(fp)) {
            fprintf(stderr, "%s:%d: line too long\n", path, line_no);
            ok = 0;
            break;
        }

        char *hash = strchr(line, '#');     /* cut the comment off */
        if (hash != NULL) {
            *hash = '\0';
        }

        char key[16];
        if (sscanf(line, "%15s", key) != 1) {
            continue;                       /* an empty line, or only a comment */
        }

        char extra;                         /* catches anything after the expected fields */
        if (strcmp(key, "stage") == 0) {
            if (sscanf(line, "%*s %d %d %c", &score->w, &score->h, &extra) != 2 ||
                score->w < 1 || score->w > MAX_STAGE || score->h < 1 || score->h > MAX_STAGE) {
                fprintf(stderr, "%s:%d: want \"stage W H\", 1..%d\n", path, line_no, MAX_STAGE);
                ok = 0;
            }
            have_stage = 1;
        } else if (strcmp(key, "tempo") == 0) {
            if (sscanf(line, "%*s %d %c", &score->tempo, &extra) != 1 ||
                score->tempo < 0 || score->tempo > 600) {
                fprintf(stderr, "%s:%d: want \"tempo BPM\", 0..600\n", path, line_no);
                ok = 0;
            }
        } else if (strcmp(key, "image") == 0) {
            if (sscanf(line, "%*s %255s %c", score->image, &extra) != 1) {
                fprintf(stderr, "%s:%d: want \"image PATH\"\n", path, line_no);
                ok = 0;
            }
        } else if (strcmp(key, "section") == 0) {
            if (score->n_sections == MAX_SECTIONS) {
                fprintf(stderr, "%s:%d: more than %d sections\n", path, line_no, MAX_SECTIONS);
                ok = 0;
                break;
            }
            Section *s = &score->sections[score->n_sections];
            if (sscanf(line, "%*s %31s %d %d %31s %31s %c",
                       s->name, &s->start, &s->end, s->theme, s->mood, &extra) != 5) {
                fprintf(stderr, "%s:%d: want \"section NAME START END THEME MOOD\"\n", path, line_no);
                ok = 0;
                break;
            }
            /* Sections are contiguous: the first starts at beat 0, each next one right after. */
            int want_start = score->n_sections == 0 ? 0 : score->sections[score->n_sections - 1].end + 1;
            if (s->start != want_start || s->end < s->start) {
                fprintf(stderr, "%s:%d: section %s must start at beat %d and not end before it\n",
                        path, line_no, s->name, want_start);
                ok = 0;
                break;
            }
            score->n_sections++;
        } else {
            fprintf(stderr, "%s:%d: unknown setting \"%s\" ignored\n", path, line_no, key);
        }
    }
    fclose(fp);

    if (ok && !have_stage) {
        fprintf(stderr, "%s: no \"stage\" line\n", path);
        ok = 0;
    }
    if (ok && score->n_sections == 0) {
        fprintf(stderr, "%s: no \"section\" line\n", path);
        ok = 0;
    }
    if (!ok) {
        return -1;
    }
    score->last_beat = score->sections[score->n_sections - 1].end;
    return 0;
}
