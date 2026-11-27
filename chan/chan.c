#include "chan.h"
#include "shm_bus.h"
#include "file_chan.h"
#include "swarm.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct chan {
    struct shm_bus *bus;      /* set for shm: channels  */
    struct file_chan *file;   /* set for file: channels */
    int read_fd;
    int write_fd;
    char *owned_path;
    char *second_owned_path;
    int listening;
    unsigned char input[4096];
    size_t input_pos;
    size_t input_end;
    char line[MAX_LINE - 1];
    size_t line_len;
    int dropping_line;
    int seen_input;
};

static chan_t *chan_alloc(void)
{
    chan_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }

    c->read_fd = -1;
    c->write_fd = -1;
    return c;
}

static const char *fifo_path(const char *addr)
{
    if (addr == NULL ||
        strncmp(addr, "fifo:", 5) != 0 ||
        addr[5] == '\0') {
        errno = EINVAL;
        return NULL;
    }

    return addr + 5;
}

static int fifo_open_fd(const char *path, int access_mode)
{
    int fd = open(path, access_mode | O_NONBLOCK);
    if (fd == -1) {
        return -1;
    }

    struct stat st;
    int error = 0;
    if (fstat(fd, &st) == -1) {
        error = errno;
    } else if (!S_ISFIFO(st.st_mode)) {
        error = EINVAL;
    }

    if (error != 0) {
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static char *fifo_peer_path(const char *path, const char *id,
                            const char *direction)
{
    /* Two dots and the terminating NUL. */
    size_t size = strlen(path) + strlen(id) + strlen(direction) + 3;
    char *peer_path = malloc(size);
    if (peer_path != NULL) {
        snprintf(peer_path, size, "%s.%s.%s", path, id, direction);
    }
    return peer_path;
}

#define SEND_WAIT_MS    250     /* a peer that reads nothing: give up after this */
#define SEND_FINISH_MS 1000     /* a message half sent: this long to send the rest */

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int remaining_ms(int64_t deadline)
{
    if (deadline < 0) {
        return -1;
    }
    int64_t left = deadline - monotonic_ms();
    return left > 0 ? (int)left : 0;
}

static int connect_retry(int64_t deadline)
{
    if (monotonic_ms() >= deadline) {
        errno = ETIMEDOUT;
        return -1;
    }
    const struct timespec delay = { .tv_nsec = 1000000L };
    nanosleep(&delay, NULL);
    return 0;
}

/* A disconnected reader must yield EPIPE without terminating the caller. */
static ssize_t fifo_write(int fd, const void *buf, size_t len)
{
    sigset_t blocked, old_mask, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    int error = pthread_sigmask(SIG_BLOCK, &blocked, &old_mask);
    if (error != 0) {
        errno = error;
        return -1;
    }
    sigpending(&pending);
    int already_pending = sigismember(&pending, SIGPIPE);

    ssize_t result = write(fd, buf, len);
    int saved_errno = errno;
    if (result == -1 && saved_errno == EPIPE && !already_pending) {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE) == 1) {
            int received;
            sigwait(&blocked, &received);
        }
    }
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    errno = saved_errno;
    return result;
}

chan_t *chan_open(const char *addr, int mode)
{
    if (addr != NULL && strncmp(addr, "shm:", 4) == 0) {
        chan_t *c = chan_alloc();
        if (c == NULL) {
            return NULL;
        }
        c->bus = shm_bus_open(addr + 4, mode);
        if (c->bus == NULL) {
            int error = errno;
            free(c);
            errno = error;
            return NULL;
        }
        return c;
    }

    if (addr != NULL && strncmp(addr, "file:", 5) == 0) {
        chan_t *c = chan_alloc();
        if (c == NULL) {
            return NULL;
        }
        c->file = file_chan_open(addr + 5, mode);
        if (c->file == NULL) {
            int error = errno;
            free(c);
            errno = error;
            return NULL;
        }
        return c;
    }

    const char *path = fifo_path(addr);
    if (path == NULL) {
        return NULL;
    }
    if (mode != CHAN_BOTH) {
        errno = EINVAL;
        return NULL;
    }

    int64_t deadline = monotonic_ms() + 3000;
    int control_fd;
    while ((control_fd = fifo_open_fd(path, O_WRONLY)) == -1) {
        if ((errno != ENXIO && errno != EINTR) ||
            connect_retry(deadline) == -1) {
            return NULL;
        }
    }

    static atomic_uint next_id;
    unsigned sequence =
        atomic_fetch_add_explicit(&next_id, 1, memory_order_relaxed);
    char id[33];
    snprintf(id, sizeof(id), "%x_%x", (unsigned)getpid(), sequence);

    char *c2s_path = fifo_peer_path(path, id, "c2s");
    char *s2c_path = fifo_peer_path(path, id, "s2c");
    chan_t *c = NULL;
    if (c2s_path == NULL || s2c_path == NULL) {
        errno = ENOMEM;
        goto fail;
    }

    c = chan_alloc();
    if (c == NULL) {
        goto fail;
    }

    if (mkfifo(c2s_path, 0600) == -1) {
        goto fail;
    }
    c->owned_path = c2s_path;
    c2s_path = NULL;

    if (mkfifo(s2c_path, 0600) == -1) {
        goto fail;
    }
    c->second_owned_path = s2c_path;
    s2c_path = NULL;

    c->read_fd = fifo_open_fd(c->second_owned_path, O_RDONLY);
    if (c->read_fd == -1) {
        goto fail;
    }

    char request[sizeof("CONNECT \n") + 32];
    size_t len = (size_t)snprintf(request, sizeof(request), "CONNECT %s\n", id);
    /* This short request fits in PIPE_BUF, so concurrent clients cannot mix lines. */
    while (fifo_write(control_fd, request, len) == -1) {
        if ((errno != EAGAIN && errno != EINTR) ||
            connect_retry(deadline) == -1) {
            goto fail;
        }
    }

    while ((c->write_fd = fifo_open_fd(c->owned_path, O_WRONLY)) == -1) {
        if ((errno != ENXIO && errno != EINTR) ||
            connect_retry(deadline) == -1) {
            goto fail;
        }
    }

    close(control_fd);
    return c;

fail:
    {
        int saved_errno = errno;
        free(c2s_path);
        free(s2c_path);
        close(control_fd);
        chan_close(c);
        errno = saved_errno;
        return NULL;
    }
}

chan_t *chan_listen(const char *addr)
{
    const char *path = fifo_path(addr);
    if (path == NULL) {
        return NULL;
    }

    struct stat st;

    if (lstat(path, &st) == 0) {
        if (!S_ISFIFO(st.st_mode)) {
            errno = EEXIST;
            return NULL;
        }

        if (unlink(path) == -1) {
            return NULL;
        }
    } else if (errno != ENOENT) {
        return NULL;
    }

    chan_t *c = chan_alloc();
    if (c == NULL) {
        return NULL;
    }

    c->owned_path = strdup(path);
    if (c->owned_path == NULL) {
        free(c);
        return NULL;
    }

    if (mkfifo(path, 0600) == -1) {
        int saved_errno = errno;
        free(c->owned_path);
        free(c);
        errno = saved_errno;
        return NULL;
    }

    c->read_fd = fifo_open_fd(path, O_RDWR);
    if (c->read_fd == -1) {
        int saved_errno = errno;
        chan_close(c);
        errno = saved_errno;
        return NULL;
    }

    c->listening = 1;
    return c;
}

static int valid_connect_id(const char *id, size_t len)
{
    if (len == 0 || len > 32) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)id[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_')) {
            return 0;
        }
    }
    return 1;
}

chan_t *chan_accept(chan_t *server, int timeout_ms)
{
    if (server == NULL || !server->listening) {
        errno = EINVAL;
        return NULL;
    }
    int64_t deadline = timeout_ms < 0 ? -1 : monotonic_ms() + timeout_ms;
    for (;;) {
        char request[MAX_LINE];
        ssize_t len = chan_recv(server, request, sizeof(request), remaining_ms(deadline));
        if (len == CHAN_TIMEOUT || len == CHAN_CLOSED) {
            errno = len == CHAN_TIMEOUT ? ETIMEDOUT : EPIPE;
            return NULL;
        }
        const size_t prefix_len = sizeof("CONNECT ") - 1;
        if (len > (ssize_t)prefix_len &&
            memcmp(request, "CONNECT ", prefix_len) == 0 &&
            valid_connect_id(request + prefix_len, (size_t)len - prefix_len)) {
            chan_t *c = chan_alloc();
            char *c2s = fifo_peer_path(server->owned_path, request + prefix_len, "c2s");
            char *s2c = fifo_peer_path(server->owned_path, request + prefix_len, "s2c");
            if (c == NULL || c2s == NULL || s2c == NULL) {
                free(c2s);
                free(s2c);
                chan_close(c);
                errno = ENOMEM;
                return NULL;
            }
            c->read_fd = fifo_open_fd(c2s, O_RDONLY);
            if (c->read_fd >= 0) {
                c->write_fd = fifo_open_fd(s2c, O_WRONLY);
            }
            if (c->read_fd >= 0 && c->write_fd >= 0) {
                c->owned_path = c2s;
                c->second_owned_path = s2c;
                return c;
            }
            /* The requester may already have stopped waiting. */
            free(c2s);
            free(s2c);
            chan_close(c);
        }
        if (deadline >= 0 && remaining_ms(deadline) == 0) {
            errno = ETIMEDOUT;
            return NULL;
        }
    }
}

ssize_t chan_recv(chan_t *c, void *buf, size_t cap, int timeout_ms)
{
    if (c != NULL && c->bus != NULL) {
        return shm_bus_recv(c->bus, buf, cap, timeout_ms);
    }
    if (c != NULL && c->file != NULL) {
        return file_chan_recv(c->file, buf, cap);   /* a file never makes us wait */
    }
    if (c == NULL || c->read_fd < 0) {
        return CHAN_CLOSED;
    }
    int64_t deadline = timeout_ms < 0 ? -1 : monotonic_ms() + timeout_ms;
    /* Before the first data, poll avoids mistaking an unopened writer for EOF. */
    int may_read = c->seen_input;
    for (;;) {
        while (c->input_pos < c->input_end) {
            unsigned char ch = c->input[c->input_pos++];
            if (ch == '\n') {
                size_t len = c->line_len;
                int too_big = c->dropping_line || len >= cap;
                c->line_len = 0;
                c->dropping_line = 0;
                if (too_big) {
                    return CHAN_TOOBIG;
                }
                memcpy(buf, c->line, len);
                ((char *)buf)[len] = '\0';
                return (ssize_t)len;
            }
            if (c->line_len < sizeof(c->line)) {
                c->line[c->line_len++] = (char)ch;
            } else {
                c->dropping_line = 1;
            }
        }

        if (!may_read) {
            struct pollfd pfd = { .fd = c->read_fd, .events = POLLIN };
            int ready = poll(&pfd, 1, remaining_ms(deadline));
            if (ready < 0 && errno == EINTR) {
                if (deadline >= 0 && remaining_ms(deadline) == 0) {
                    return CHAN_TIMEOUT;
                }
                continue;
            }
            if (ready == 0) {
                return CHAN_TIMEOUT;
            }
            if (ready < 0 || (pfd.revents & POLLNVAL)) {
                return CHAN_CLOSED;
            }
        }
        /* Drain any final bytes before treating a hangup as EOF. */
        ssize_t count = read(c->read_fd, c->input, sizeof(c->input));
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            may_read = 0;
            continue;
        }
        if (count <= 0) {
            return CHAN_CLOSED;
        }
        c->input_pos = 0;
        c->input_end = (size_t)count;
        c->seen_input = 1;
        may_read = 1;
    }
}

int chan_send(chan_t *c, const void *msg, size_t len)
{
    if (c != NULL && c->bus != NULL) {
        return shm_bus_send(c->bus, msg, len);
    }
    if (c != NULL && c->file != NULL) {
        return file_chan_send(c->file, msg, len);
    }
    if (c == NULL || c->write_fd < 0) {
        return CHAN_CLOSED;
    }
    const char *bytes = msg;
    char *with_newline = NULL;
    if (len == 0 || bytes[len - 1] != '\n') {
        if (len == SIZE_MAX) {
            return CHAN_TOOBIG;
        }
        with_newline = malloc(len + 1);
        if (with_newline == NULL) {
            return CHAN_TOOBIG;
        }
        if (len != 0) {
            memcpy(with_newline, bytes, len);
        }
        with_newline[len++] = '\n';
        bytes = with_newline;
    }

    /* A peer that does not read (frozen) holds us up for at most SEND_WAIT_MS. But once part of
     * a message is in the pipe, we give it SEND_FINISH_MS more to take the rest: half a message
     * would glue the next one onto it. Short messages (< PIPE_BUF) are written whole or not. */
    size_t sent = 0;
    int extended = 0;
    int64_t deadline = monotonic_ms() + SEND_WAIT_MS;
    while (sent < len) {
        ssize_t count = fifo_write(c->write_fd, bytes + sent, len - sent);
        if (count > 0) {
            sent += (size_t)count;
            if (!extended && sent < len) {
                extended = 1;
                deadline = monotonic_ms() + SEND_FINISH_MS;
            }
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            struct pollfd pfd = { .fd = c->write_fd, .events = POLLOUT };
            int ready = poll(&pfd, 1, remaining_ms(deadline));
            if ((ready > 0 || (ready < 0 && errno == EINTR)) &&
                remaining_ms(deadline) > 0) {
                continue;
            }
        }
        break;
    }
    free(with_newline);
    if (sent > 0 && sent < len) {
        /* Half a message is in the pipe and the peer still does not read: anything sent after
         * it would be glued onto it and the peer would read garbage. So this channel is broken
         * now: no more sends on it (the peer is frozen or gone anyway). */
        close(c->write_fd);
        c->write_fd = -1;
    }
    return sent == len ? 0 : CHAN_CLOSED;
}

int chan_addr(chan_t *c, int side, char *host, size_t n)
{
    if (c == NULL || (side != CHAN_LOCAL && side != CHAN_REMOTE)) {
        errno = EINVAL;
        return -1;
    }
    if (host != NULL && n > 0) {
        host[0] = '\0';
    }
    return 0;
}

void chan_close(chan_t *c)
{
    if (c == NULL) {
        return;
    }
    if (c->bus != NULL) {
        shm_bus_close(c->bus);
    }
    if (c->file != NULL) {
        file_chan_close(c->file);
    }

    if (c->read_fd >= 0) {
        close(c->read_fd);
    }

    if (c->write_fd >= 0) {
        close(c->write_fd);
    }

    if (c->owned_path != NULL) {
        unlink(c->owned_path);
        free(c->owned_path);
    }

    if (c->second_owned_path != NULL) {
        unlink(c->second_owned_path);
        free(c->second_owned_path);
    }

    free(c);
}
