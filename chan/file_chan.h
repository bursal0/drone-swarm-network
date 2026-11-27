/* file_chan.h — the file: scheme (PROTOCOL.md Section 1.4), used only by chan.c.
 *
 * A recording is a plain file of messages. Each message is stored as
 *   [4-byte length, little-endian][that many bytes]
 * and nothing else is in the file.
 */
#ifndef FILE_CHAN_H
#define FILE_CHAN_H

#include <stddef.h>
#include <sys/types.h>

struct file_chan;

/* mode CHAN_SEND: create (or empty) the file. CHAN_RECV: open an existing one (ENOENT if none). */
struct file_chan *file_chan_open(const char *path, int mode);

/* Append one message. 0, CHAN_CLOSED or CHAN_TOOBIG. */
int file_chan_send(struct file_chan *fc, const void *msg, size_t len);

/* Read the next message. Its length, CHAN_CLOSED at the end, or CHAN_TOOBIG. */
ssize_t file_chan_recv(struct file_chan *fc, void *buf, size_t cap);

void file_chan_close(struct file_chan *fc);

#endif
