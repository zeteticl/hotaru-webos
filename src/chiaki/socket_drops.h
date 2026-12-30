/* chiaki/socket_drops.h - identify one stream socket for low-frequency UDP drop sampling */
#ifndef HOTARU_SOCKET_DROPS_H
#define HOTARU_SOCKET_DROPS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    int fd;
    uint64_t inode;
    bool ipv6;
} session_socket_t;

/* Non-owning snapshot taken at connect. Inode zero means the identity is unavailable. */
session_socket_t session_socket_id(int fd);

/* The caller owns the open /proc/net/udp or udp6 table. Returns an unsigned 32-bit total
 * as int64_t, or -1 for unsupported hosts, stale file descriptors or missing counters. */
int64_t session_socket_drops(session_socket_t stream, FILE *table);

/* Only compare observations from the same connection. Rebase on the next valid sample
 * when a read fails, the socket changes or the counter rolls back. */
static inline int64_t session_socket_drop_delta(int64_t previous, int64_t current) {
    if (previous < 0 || current < previous || current > UINT32_MAX) return -1;
    return current - previous;
}

#endif /* HOTARU_SOCKET_DROPS_H */
