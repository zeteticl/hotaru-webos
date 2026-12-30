/* chiaki/socket_drops.c - Linux UDP counters by inode, adapted from renjfk/hotaru-webos #46 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "socket_drops.h"

#ifdef __linux__
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

static uint64_t socket_inode(int fd) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISSOCK(st.st_mode)) return 0;
    return (uint64_t)st.st_ino;
}

session_socket_t session_socket_id(int fd) {
    session_socket_t id = { 0 };
    uint64_t inode = socket_inode(fd);
    if (!inode) return id;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    int type = 0;
    socklen_t size = sizeof(type);
    if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0) return id;
    if (addr.ss_family != AF_INET && addr.ss_family != AF_INET6) return id;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) != 0 || type != SOCK_DGRAM || socket_inode(fd) != inode)
        return id;
    id.fd = fd;
    id.inode = inode;
    id.ipv6 = addr.ss_family == AF_INET6;
    return id;
}

static bool decimal(const char *field, uint64_t *value) {
    if (!field || *field < '0' || *field > '9') return false;
    char *end;
    errno = 0;
    unsigned long long n = strtoull(field, &end, 10);
    if (errno || *end) return false;
    *value = (uint64_t)n;
    return true;
}

int64_t session_socket_drops(session_socket_t stream, FILE *table) {
    if (!table || !stream.inode || socket_inode(stream.fd) != stream.inode) return -1;
    char line[512];
    const char *spaces = " \t\r\n";
    while (fgets(line, sizeof(line), table)) {
        if (!strchr(line, '\n')) return -1; /* Reject truncated lines before reading a partial counter. */
        /* In both tables the queue and timer pairs each occupy one field. Inode is field 10,
         * drops is field 13. A missing column on older kernels means the counter is unknown. */
        char *save = NULL;
        const char *field = strtok_r(line, spaces, &save);
        for (int i = 1; field && i < 10; ++i) field = strtok_r(NULL, spaces, &save);
        uint64_t inode, drops;
        if (!decimal(field, &inode) || inode != stream.inode) continue;
        for (int i = 0; field && i < 3; ++i) field = strtok_r(NULL, spaces, &save);
        if (!decimal(field, &drops) || drops > UINT32_MAX || strtok_r(NULL, spaces, &save)) return -1;
        /* The stream may have closed while procfs was being read. */
        return socket_inode(stream.fd) == stream.inode ? (int64_t)drops : -1;
    }
    return -1;
}
#else
session_socket_t session_socket_id(int fd) {
    (void)fd;
    session_socket_t unavailable = { 0 };
    return unavailable;
}

int64_t session_socket_drops(session_socket_t stream, FILE *table) {
    (void)stream;
    (void)table;
    return -1;
}
#endif
