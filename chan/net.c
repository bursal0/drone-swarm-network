/* net.c — sockets for the tcp: and udp: schemes (PROTOCOL.md 1.1, 1.2 and 1.5).
 *
 * A TCP server is made in four steps: socket() makes an endpoint, bind() gives it an address
 * (host + port), listen() lets clients knock, accept() opens one connection per client. A client
 * needs two: socket() and connect(). Every socket here is non-blocking, as the FIFOs are: we wait
 * with poll() and a timeout, so nobody can hang on a peer that never answers.
 *
 * UDP has no connections: a datagram is sent to an address and arrives whole, or not at all.
 *
 * Addresses are IPv4 ("127.0.0.2", "10.1.2.3" or a host name such as "localhost").
 */
#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int net_split(const char *hostport, char *host, size_t host_len, char *port, size_t port_len)
{
    const char *colon = hostport != NULL ? strrchr(hostport, ':') : NULL;   /* HOST may be empty */
    if (colon == NULL || (size_t)(colon - hostport) >= host_len || colon[1] == '\0' ||
        strlen(colon + 1) >= port_len) {
        errno = EINVAL;
        return -1;
    }
    long value = 0;
    for (const char *p = colon + 1; *p != '\0'; p++) {
        if (*p < '0' || *p > '9' || (value = value * 10 + (*p - '0')) > 65535) {
            errno = EINVAL;
            return -1;
        }
    }
    memcpy(host, hostport, (size_t)(colon - hostport));
    host[colon - hostport] = '\0';
    strcpy(port, colon + 1);
    return 0;
}

/* Host name and port -> addresses. passive: for a server (an empty host means every address). */
static struct addrinfo *resolve(const char *host, const char *port, int socktype, int passive)
{
    struct addrinfo hints, *list = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = socktype;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    int rc = getaddrinfo(host[0] != '\0' ? host : NULL, port, &hints, &list);
    if (rc != 0) {
        errno = rc == EAI_SYSTEM ? errno : EINVAL;
        return NULL;
    }
    return list;
}

static void set_nonblocking(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/* Lines are small and must go out at once (a BEAT, an ACK). Nagle's algorithm would hold a small
 * write back for up to ~40 ms, hoping to send it together with the next one: switch it off. */
static void no_delay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));   /* macOS: EPIPE, no signal */
#endif
}

/* SWARM_BIND, if set: the address every socket of this process uses (PROTOCOL.md 1.5). */
static const char *bind_env(void)
{
    const char *b = getenv("SWARM_BIND");
    return b != NULL && b[0] != '\0' ? b : NULL;
}

/* -------------------------------------------------------------------------- the server */

/* A server socket of this type bound to hostport. TCP also listens; UDP needs no more. */
static int server_fd(const char *hostport, int socktype)
{
    char host[256], port[8];
    if (net_split(hostport, host, sizeof(host), port, sizeof(port)) != 0) {
        return -1;
    }
    if (host[0] == '\0' && bind_env() != NULL) {
        snprintf(host, sizeof(host), "%s", bind_env());    /* "tcp::9000" with SWARM_BIND */
    }
    struct addrinfo *list = resolve(host, port, socktype, 1);
    if (list == NULL) {
        return -1;
    }
    int fd = -1, err = EADDRNOTAVAIL;
    for (struct addrinfo *ai = list; ai != NULL && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        /* A port the last run used may sit in TIME_WAIT for a minute: allow it again at once. */
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        /* The backlog: how many clients may knock before we accept() them. 184 performers
         * start at once, so ask for the most the system allows. */
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 ||
            (socktype == SOCK_STREAM && listen(fd, SOMAXCONN) != 0)) {
            err = errno;
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(list);
    if (fd < 0) {
        errno = err;
        return -1;
    }
    set_nonblocking(fd);
    return fd;
}

int tcp_listen_fd(const char *hostport)
{
    return server_fd(hostport, SOCK_STREAM);
}

int udp_listen_fd(const char *hostport)
{
    return server_fd(hostport, SOCK_DGRAM);
}

int tcp_accept_fd(int listen_fd, int timeout_ms)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct pollfd pfd = { .fd = listen_fd, .events = POLLIN };
        int ready = poll(&pfd, 1, timeout_ms);
        if (ready == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (ready > 0) {
            int fd = accept(listen_fd, NULL, NULL);
            if (fd >= 0) {
                set_nonblocking(fd);
                no_delay(fd);
                return fd;
            }
            /* The client gave up between poll and accept (ECONNABORTED), or EAGAIN: go on. */
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED && errno != EINTR) {
                return -1;
            }
        } else if (errno != EINTR) {
            return -1;
        }
        if (timeout_ms >= 0) {                       /* what is left of the timeout */
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long spent = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
            if (spent >= timeout_ms) {
                errno = ETIMEDOUT;
                return -1;
            }
            timeout_ms -= (int)spent;
            t0 = now;
        }
    }
}

/* -------------------------------------------------------------------------- the client */

/* Connect fd to addr, but wait at most timeout_ms. A non-blocking connect() returns at once with
 * EINPROGRESS; the socket becomes writable when the handshake is over, and SO_ERROR then says
 * how it went (0, or ECONNREFUSED when nobody listens). */
static int connect_within(int fd, const struct sockaddr *addr, socklen_t len, int timeout_ms)
{
    set_nonblocking(fd);
    if (connect(fd, addr, len) == 0) {
        return 0;
    }
    if (errno != EINPROGRESS) {
        return -1;
    }
    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    int ready;
    do {
        ready = poll(&pfd, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready == 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    int err = 0;
    socklen_t err_len = sizeof(err);
    if (ready < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) != 0) {
        return -1;
    }
    if (err != 0) {
        errno = err;
        return -1;
    }
    return 0;
}

/* SWARM_BIND: make the connection leave from that address (any free port). */
static int bind_local(int fd, int socktype)
{
    if (bind_env() == NULL) {
        return 0;
    }
    struct addrinfo *local = resolve(bind_env(), "0", socktype, 1);
    if (local == NULL) {
        return -1;
    }
    int rc = bind(fd, local->ai_addr, local->ai_addrlen);
    freeaddrinfo(local);
    return rc;
}

int tcp_connect_fd(const char *hostport, int timeout_ms)
{
    char host[256], port[8];
    if (net_split(hostport, host, sizeof(host), port, sizeof(port)) != 0) {
        return -1;
    }
    struct addrinfo *list = resolve(host, port, SOCK_STREAM, 0);
    if (list == NULL) {
        return -1;
    }
    int fd = -1, err = ECONNREFUSED;
    for (struct addrinfo *ai = list; ai != NULL && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        if (bind_local(fd, SOCK_STREAM) != 0 ||
            connect_within(fd, ai->ai_addr, ai->ai_addrlen, timeout_ms) != 0) {
            err = errno;
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(list);
    if (fd < 0) {
        errno = err;
        return -1;
    }
    no_delay(fd);
    return fd;
}

/* A UDP "connect" sends nothing: it only fixes the one address this socket talks to. Then send()
 * needs no address, datagrams from anybody else are filtered out, and when nobody listens there
 * the kernel's "port unreachable" answer comes back to us as ECONNREFUSED. */
int udp_connect_fd(const char *hostport)
{
    char host[256], port[8];
    if (net_split(hostport, host, sizeof(host), port, sizeof(port)) != 0) {
        return -1;
    }
    struct addrinfo *list = resolve(host, port, SOCK_DGRAM, 0);
    if (list == NULL) {
        return -1;
    }
    int fd = -1, err = EADDRNOTAVAIL;
    for (struct addrinfo *ai = list; ai != NULL && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        if (bind_local(fd, SOCK_DGRAM) != 0 || connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            err = errno;
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(list);
    if (fd < 0) {
        errno = err;
        return -1;
    }
    set_nonblocking(fd);
    return fd;
}

/* -------------------------------------------------------------------------- addresses */

int net_addr(int fd, int remote, char *host, size_t n)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    int rc = remote ? getpeername(fd, (struct sockaddr *)&ss, &len)
                    : getsockname(fd, (struct sockaddr *)&ss, &len);
    if (rc != 0) {
        return -1;
    }
    char h[NI_MAXHOST], p[NI_MAXSERV];
    if (getnameinfo((struct sockaddr *)&ss, len, h, sizeof(h), p, sizeof(p),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return -1;
    }
    if (host != NULL && n > 0) {
        snprintf(host, n, "%s", h);
    }
    return atoi(p);
}
