#ifndef SHM_BUS_H
#define SHM_BUS_H

#include <stddef.h>
#include <sys/types.h>

struct shm_bus;

struct shm_bus *shm_bus_open(const char *name, int mode);
int shm_bus_send(struct shm_bus *bus, const void *msg, size_t len);
ssize_t shm_bus_recv(struct shm_bus *bus, void *buf, size_t cap, int timeout_ms);
void shm_bus_close(struct shm_bus *bus);

#endif
