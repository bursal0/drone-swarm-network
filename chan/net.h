/* net.h — the socket part of the channel API (PROTOCOL.md 1.1, 1.2, 1.5), used only by chan.c.
 *
 * These functions only make and inspect sockets. Reading and writing lines on a TCP socket is the
 * same code as for a FIFO (chan.c): both are a byte stream behind a file descriptor.
 */
#ifndef NET_H
#define NET_H

#include <stddef.h>

/* "HOST:PORT" (the part after "tcp:" or "udp:") split into host and port. An empty host gives
 * host[0] == '\0'. -1 (errno EINVAL) if it is not HOST:PORT with a port 0..65535. */
int net_split(const char *hostport, char *host, size_t host_len, char *port, size_t port_len);

/* tcp: a listening socket for "HOST:PORT" (empty host: SWARM_BIND, or every address). */
int tcp_listen_fd(const char *hostport);

/* tcp: wait up to timeout_ms for a client on a listening socket. -1 with ETIMEDOUT if none. */
int tcp_accept_fd(int listen_fd, int timeout_ms);

/* tcp: connect to "HOST:PORT", giving up after timeout_ms. -1 with errno (ECONNREFUSED: nobody
 * listens there). The connection leaves from SWARM_BIND if it is set. */
int tcp_connect_fd(const char *hostport, int timeout_ms);

/* udp: a socket bound to "HOST:PORT" that receives from anybody (a server: the captain's radio).
 * An empty host: SWARM_BIND, or every address. */
int udp_listen_fd(const char *hostport);

/* udp: a socket that talks to the one address "HOST:PORT" (a client: a performer). */
int udp_connect_fd(const char *hostport);

/* chan_addr for a socket: the numeric host of this side (local) or the other (remote) into
 * host, and the port as the result. -1 on error. */
int net_addr(int fd, int remote, char *host, size_t n);

#endif
