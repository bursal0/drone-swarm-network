/* frame.h — the checksum of the binary Frame (PROTOCOL.md 6.1), shared by the center (which
 * writes frames) and the viewer (which checks them). */
#ifndef FRAME_H
#define FRAME_H

#include <stdint.h>
#include "swarm.h"

/* The 32-bit FNV-1a hash of all sizeof(Frame) bytes of f, computed with check = 0. */
uint32_t frame_checksum(const Frame *f);

/* Set f->magic and f->check, so a reader can tell the frame is whole. */
void frame_seal(Frame *f);

/* 1 if f is a whole frame (right magic and checksum), else 0. */
int frame_ok(const Frame *f);

#endif
