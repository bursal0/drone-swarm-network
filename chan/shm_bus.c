#include "shm_bus.h"
#include "chan.h"
#include "swarm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LLONG_LOCK_FREE == 2,
               "shared memory requires lock-free atomics");
_Static_assert(sizeof(unsigned int) == 4, "shared words must have four bytes");

#define FRAME_WORDS ((sizeof(Frame) + sizeof(unsigned int) - 1) / sizeof(unsigned int))

struct frame_slot {
    atomic_ullong version;
    atomic_uint len;
    atomic_uint words[FRAME_WORDS];
};

struct shared_frames {
    atomic_ullong published;
    atomic_uint closed;
    struct frame_slot slots[2];
};

struct shm_bus {
    struct shared_frames *shared;
    char *writer_name;
    unsigned long long last_seen;
};

struct shm_bus *shm_bus_open(const char *name, int mode)
{
    if (*name == '\0' || strchr(name, '/') != NULL ||
        (mode != CHAN_SEND && mode != CHAN_RECV)) {
        errno = EINVAL;
        return NULL;
    }

    struct shm_bus *bus = calloc(1, sizeof(*bus));
    size_t name_size = strlen(name) + 2;
    char *object_name = malloc(name_size);
    if (bus == NULL || object_name == NULL) {
        free(bus);
        free(object_name);
        errno = ENOMEM;
        return NULL;
    }
    object_name[0] = '/';
    memcpy(object_name + 1, name, name_size - 1);

    int writer = mode == CHAN_SEND;
    int created = 0;
    int fd = -1;
    if (writer && shm_unlink(object_name) == -1 && errno != ENOENT) {
        goto fail;
    }
    fd = shm_open(object_name, writer ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY, 0600);
    if (fd == -1) {
        goto fail;
    }
    created = writer;

    const size_t map_size = sizeof(struct shared_frames);
    if (writer) {
        /* A new object starts zeroed: no version has been published. */
        if (ftruncate(fd, (off_t)map_size) == -1) {
            goto fail;
        }
    } else {
        struct stat st;
        if (fstat(fd, &st) == -1) {
            goto fail;
        }
        /* Not sized yet (the writer is between shm_open and ftruncate): try again later. Only
         * "too small" counts: some systems (macOS) round the size up to whole pages. */
        if (st.st_size < (off_t)map_size) {
            errno = EAGAIN;
            goto fail;
        }
    }

    void *mapping = mmap(NULL, map_size, writer ? PROT_READ | PROT_WRITE : PROT_READ,
                         MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        goto fail;
    }
    close(fd);
    bus->shared = mapping;
    if (writer) {
        bus->writer_name = object_name;
    } else {
        free(object_name);
    }
    return bus;

fail:
    {
        int error = errno;
        if (fd >= 0) {
            close(fd);
        }
        if (created) {
            shm_unlink(object_name);
        }
        free(object_name);
        free(bus);
        errno = error;
        return NULL;
    }
}

int shm_bus_send(struct shm_bus *bus, const void *msg, size_t len)
{
    if (bus->writer_name == NULL) {
        return CHAN_CLOSED;
    }
    if (len > sizeof(Frame)) {
        return CHAN_TOOBIG;
    }

    struct shared_frames *shared = bus->shared;
    unsigned long long version = atomic_load(&shared->published) + 1;
    struct frame_slot *slot = &shared->slots[version % 2];
    atomic_store(&slot->version, 0);
    atomic_store(&slot->len, (unsigned int)len);
    for (size_t offset = 0; offset < len; offset += sizeof(unsigned int)) {
        unsigned int word = 0;
        size_t count = len - offset;
        if (count > sizeof(word)) {
            count = sizeof(word);
        }
        memcpy(&word, (const unsigned char *)msg + offset, count);
        atomic_store(&slot->words[offset / sizeof(word)], word);
    }
    atomic_store(&slot->version, version);
    atomic_store(&shared->published, version);
    return 0;
}

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

ssize_t shm_bus_recv(struct shm_bus *bus, void *buf, size_t cap, int timeout_ms)
{
    if (bus->writer_name != NULL) {
        return CHAN_CLOSED;
    }
    int64_t deadline = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    struct shared_frames *shared = bus->shared;
    for (;;) {
        /* Read closed first so a final publication is visible before EOF. */
        unsigned int closed = atomic_load(&shared->closed);
        unsigned long long version = atomic_load(&shared->published);
        int newer = version != bus->last_seen;
        if (newer) {
            struct frame_slot *slot = &shared->slots[version % 2];
            if (atomic_load(&slot->version) == version) {
                unsigned char snapshot[sizeof(Frame)];
                size_t len = atomic_load(&slot->len);
                int fits = len <= cap;
                if (fits) {
                    for (size_t offset = 0; offset < len; offset += sizeof(unsigned int)) {
                        unsigned int word = atomic_load(&slot->words[offset / sizeof(unsigned int)]);
                        size_t count = len - offset;
                        if (count > sizeof(word)) {
                            count = sizeof(word);
                        }
                        memcpy(snapshot + offset, &word, count);
                    }
                }
                if (atomic_load(&slot->version) == version) {
                    bus->last_seen = version;
                    if (!fits) {
                        return CHAN_TOOBIG;
                    }
                    if (len != 0) {
                        memcpy(buf, snapshot, len);
                    }
                    if (len < cap) {
                        ((char *)buf)[len] = '\0';
                    }
                    return (ssize_t)len;
                }
            }
        } else if (closed) {
            return CHAN_CLOSED;
        }
        if (deadline >= 0 && now_ms() >= deadline) {
            return CHAN_TIMEOUT;
        }
        if (!newer) {
            const struct timespec delay = { .tv_nsec = 1000000L };
            nanosleep(&delay, NULL);
        }
    }
}

void shm_bus_close(struct shm_bus *bus)
{
    if (bus->writer_name != NULL) {
        atomic_store(&bus->shared->closed, 1);
        shm_unlink(bus->writer_name);
        free(bus->writer_name);
    }
    munmap(bus->shared, sizeof(*bus->shared));
    free(bus);
}
