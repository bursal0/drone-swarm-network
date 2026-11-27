/* image.c — read a plain PGM ("P2") picture.
 *
 *   P2
 *   # a comment
 *   64 36          width and height
 *   15             the maximum value
 *   0 0 3 4 ...    one number per pixel, row by row
 *
 * A correct file has exactly width * height pixel numbers, laid out any way. The pictures given
 * with the skeleton do not: their lines are the rows of the picture, but some rows have a number or
 * two too many or too few. So when the count is wrong we fall back to "each line is one row":
 * extra numbers at the end of a row, and extra rows, are dropped; missing ones are empty.
 */
#include "image.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One pixel number of the file, and where it was: its line (row) and its place in that line. */
typedef struct {
    uint8_t  value;
    uint16_t row, col;
} Number;

#define MAX_NUMBERS (2 * MAX_STAGE * MAX_STAGE)   /* a broken file may have more than w * h */

/* The next header number, skipping spaces, newlines and '#' comments.
 * 1: a number was read into *out. 0: the end of the file. -1: something that is not a number. */
static int read_number(FILE *fp, long *out)
{
    int c;
    for (;;) {
        c = fgetc(fp);
        if (c == EOF) {
            return 0;
        }
        if (c == '#') {                     /* a comment runs to the end of its line */
            while (c != '\n' && c != EOF) {
                c = fgetc(fp);
            }
            continue;
        }
        if (!isspace(c)) {
            break;
        }
    }
    if (!isdigit(c)) {
        return -1;
    }
    long value = 0;
    while (isdigit(c)) {
        value = value * 10 + (c - '0');
        if (value > 65535) {
            return -1;
        }
        c = fgetc(fp);
    }
    if (c == '#') {
        ungetc(c, fp);                      /* "15#comment": the comment is skipped later */
    } else if (c != EOF && !isspace(c)) {
        return -1;                          /* "12ab" */
    }
    *out = value;
    return 1;
}

int image_load(const char *path, Image *img)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        perror(path);
        return -1;
    }
    memset(img, 0, sizeof(*img));

    long w = 0, h = 0, maxval = 0;
    char magic[3] = { 0 };

    /* 1) The header: "P2", width, height, maximum value. */
    if (fread(magic, 1, 2, fp) != 2 || strcmp(magic, "P2") != 0) {
        fprintf(stderr, "%s: not a plain PGM (it must start with P2)\n", path);
        fclose(fp);
        return -1;
    }
    if (read_number(fp, &w) != 1 || read_number(fp, &h) != 1 || read_number(fp, &maxval) != 1 ||
        w < 1 || w > MAX_STAGE || h < 1 || h > MAX_STAGE || maxval < 1) {
        fprintf(stderr, "%s: bad header (want width and height 1..%d, then the maximum value)\n",
                path, MAX_STAGE);
        fclose(fp);
        return -1;
    }

    /* 2) Every pixel number, remembering the line it was on. */
    Number *nums = malloc(MAX_NUMBERS * sizeof(Number));
    if (nums == NULL) {
        fclose(fp);
        return -1;
    }
    long count = 0;
    int row = 0;
    int ok = 1;
    char line[8192];

    while (ok && fgets(line, sizeof(line), fp) != NULL) {
        char *hash = strchr(line, '#');
        if (hash != NULL) {
            *hash = '\0';
        }
        int col = 0;
        char *p = line;
        for (;;) {
            while (isspace((unsigned char)*p)) {
                p++;
            }
            if (*p == '\0') {
                break;                      /* the end of this line */
            }
            char *end;
            long v = strtol(p, &end, 10);
            if (end == p || (*end != '\0' && !isspace((unsigned char)*end))) {
                fprintf(stderr, "%s: \"%.10s\" is not a number\n", path, p);
                ok = 0;
                break;
            }
            if (v < 0 || v > maxval || v >= NCOLORS) {
                fprintf(stderr, "%s: pixel value %ld, want 0..%d\n", path, v, NCOLORS - 1);
                ok = 0;
                break;
            }
            if (count == MAX_NUMBERS) {
                fprintf(stderr, "%s: far too many pixels\n", path);
                ok = 0;
                break;
            }
            nums[count].value = (uint8_t)v;
            nums[count].row = (uint16_t)(row < 65535 ? row : 65535);
            nums[count].col = (uint16_t)(col < 65535 ? col : 65535);
            count++;
            col++;
            p = end;
        }
        if (col > 0) {
            row++;                          /* only lines that held numbers are rows */
        }
    }
    fclose(fp);
    if (!ok) {
        free(nums);
        return -1;
    }

    /* 3) Place the pixels. */
    img->w = (int)w;
    img->h = (int)h;
    if (count == w * h) {
        for (long i = 0; i < count; i++) {          /* a correct file: row by row, any layout */
            img->pix[i] = nums[i].value;
        }
    } else {
        long dropped = 0;
        for (long i = 0; i < count; i++) {          /* the fallback: each line is one row */
            if (nums[i].row < h && nums[i].col < w) {
                img->pix[nums[i].row * w + nums[i].col] = nums[i].value;
            } else if (nums[i].value != 0) {
                dropped++;
            }
        }
        fprintf(stderr, "%s: %ld pixels instead of %ld; read each line as one row "
                "(%d rows, %ld colored pixels outside %ldx%ld dropped)\n",
                path, count, w * h, row, dropped, w, h);
    }
    free(nums);
    return 0;
}

int image_at(const Image *img, int x, int y)
{
    if (x < 0 || y < 0 || x >= img->w || y >= img->h) {
        return 0;
    }
    return img->pix[y * img->w + x];
}
