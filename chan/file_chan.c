/* file_chan.c — the file: scheme: a recording of messages, read back from the start.
 *
 * The center writes one Frame per beat here (--record file:PATH). Later a viewer or
 * tests/framecheck reads the frames back, in order, to replay or audit the show.
 */
#include "file_chan.h"
#include "chan.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

struct file_chan {
    FILE *fp;       /* the open file                                   */
    int writing;    /* 1: opened with CHAN_SEND, 0: opened with CHAN_RECV */
};

struct file_chan *file_chan_open(const char *path, int mode)
{
    if (path == NULL || *path == '\0' || (mode != CHAN_SEND && mode != CHAN_RECV)) {
        errno = EINVAL;
        return NULL;
    }

    struct file_chan *fc = calloc(1, sizeof(*fc));
    if (fc == NULL) {
        return NULL;                        /* calloc already set errno = ENOMEM */
    }

    fc->writing = (mode == CHAN_SEND);
    /* "wb": create the file, or empty an old one. "rb": it must exist (else errno = ENOENT). */
    fc->fp = fopen(path, fc->writing ? "wb" : "rb");
    if (fc->fp == NULL) {
        int saved = errno;                  /* free() could change errno: keep fopen's error */
        free(fc);
        errno = saved;
        return NULL;
    }
    return fc;
}

int file_chan_send(struct file_chan *fc, const void *msg, size_t len)
{
    if (fc == NULL || !fc->writing) {
        return CHAN_CLOSED;
    }
    if (len > UINT32_MAX) {                 /* the length must fit in 4 bytes */
        return CHAN_TOOBIG;
    }

    /* Little-endian: the lowest byte first. We build it byte by byte, so the file is the same
     * on every machine, whatever order that machine keeps integers in. */
    unsigned char head[4];
    head[0] = (unsigned char)(len & 0xff);
    head[1] = (unsigned char)((len >> 8) & 0xff);
    head[2] = (unsigned char)((len >> 16) & 0xff);
    head[3] = (unsigned char)((len >> 24) & 0xff);

    if (fwrite(head, 1, 4, fc->fp) != 4) {
        return CHAN_CLOSED;
    }
    if (len > 0 && fwrite(msg, 1, len, fc->fp) != len) {
        return CHAN_CLOSED;
    }
    /* Push the message from stdio's buffer into the file now, so a reader sees every finished
     * beat even while the show is still running (and a crash loses at most one message). */
    if (fflush(fc->fp) != 0) {
        return CHAN_CLOSED;
    }
    return 0;
}

ssize_t file_chan_recv(struct file_chan *fc, void *buf, size_t cap)
{
    if (fc == NULL || fc->writing) {
        return CHAN_CLOSED;
    }

    /* 1) The 4-byte length. Fewer than 4 bytes left means the end of the recording. */
    unsigned char head[4];
    if (fread(head, 1, 4, fc->fp) != 4) {
        return CHAN_CLOSED;
    }
    size_t len = (size_t)head[0]
               | (size_t)head[1] << 8
               | (size_t)head[2] << 16
               | (size_t)head[3] << 24;

    /* 2) Too big for the caller's buffer: skip its bytes so the next call gets the next one. */
    if (len > cap) {
        unsigned char scratch[1024];
        size_t left = len;
        while (left > 0) {
            size_t chunk = left < sizeof(scratch) ? left : sizeof(scratch);
            if (fread(scratch, 1, chunk, fc->fp) != chunk) {
                return CHAN_CLOSED;         /* cut short: that is the end */
            }
            left -= chunk;
        }
        return CHAN_TOOBIG;
    }

    /* 3) The bytes themselves. A message cut short (the recorder crashed) counts as the end. */
    if (len > 0 && fread(buf, 1, len, fc->fp) != len) {
        return CHAN_CLOSED;
    }
    if (len < cap) {
        ((char *)buf)[len] = '\0';          /* so a text message is a C string */
    }
    return (ssize_t)len;
}

void file_chan_close(struct file_chan *fc)
{
    if (fc == NULL) {
        return;
    }
    fclose(fc->fp);                         /* also flushes anything left in the buffer */
    free(fc);
}
