/* frame.c — the checksum of the binary Frame (PROTOCOL.md 6.1). */
#include "frame.h"

#include <stddef.h>

uint32_t frame_checksum(const Frame *f)
{
    Frame copy = *f;
    copy.check = 0;                         /* the checksum is computed as if check were 0 */
    const unsigned char *p = (const unsigned char *)&copy;
    uint32_t h = 2166136261u;               /* FNV-1a: start value ...                    */
    for (size_t i = 0; i < sizeof(copy); i++) {
        h = (h ^ p[i]) * 16777619u;         /* ... then for each byte: xor, multiply      */
    }
    return h;
}

void frame_seal(Frame *f)
{
    f->magic = FRAME_MAGIC;
    f->check = frame_checksum(f);
}

int frame_ok(const Frame *f)
{
    return f->magic == FRAME_MAGIC && f->check == frame_checksum(f);
}
