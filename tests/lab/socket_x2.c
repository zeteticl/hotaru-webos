/* tests/lab/socket_x2.c - local socket identity and synthetic Linux UDP table regressions */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "chiaki/socket_drops.h"

#include <assert.h>
#include <stdio.h>

#ifdef NDEBUG
#error "The socket counter regression needs assertions enabled"
#endif

static void test_delta(void) {
    assert(session_socket_drop_delta(-1, 9) == -1);
    assert(session_socket_drop_delta(9, -1) == -1);
    assert(session_socket_drop_delta(9, 8) == -1);
    assert(session_socket_drop_delta(UINT32_MAX, 0) == -1);
    assert(session_socket_drop_delta(0, (int64_t)UINT32_MAX + 1) == -1);
    assert(session_socket_drop_delta(0, UINT32_MAX) == UINT32_MAX);
    assert(session_socket_drop_delta(0, 0) == 0);
    assert(session_socket_drop_delta(99, 99) == 0);
    assert(session_socket_drop_delta(8, 11) == 3);
}

#ifdef __linux__
#include <sys/socket.h>
#include <unistd.h>

static const char row4[] = " 1: 0100007F:2345 00000000:0000 07 0:0 00:0 0 1000 0 ";
static const char row6[] = " 2: 00000000000000000000000000000000:2345 00000000000000000000000000000000:0000"
                           " 07 0:0 00:0 0 1000 0 ";

/* No bind, connect or packets. An unbound socket supplies the real inode for this fixture. */
static int64_t sample(session_socket_t id, const char *row, uint64_t inode, const char *suffix) {
    FILE *f = tmpfile();
    assert(f);
    const char *header = "sl local_address rem_address st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n";
    assert(fputs(header, f) != EOF);
    assert(fprintf(f, "%s%llu 2 0000%s", row, (unsigned long long)inode, suffix) > 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    int64_t n = session_socket_drops(id, f);
    assert(fclose(f) == 0);
    return n;
}

static void test_udp(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    session_socket_t id = session_socket_id(fd);
    assert(id.fd == fd && id.inode && !id.ipv6);
    assert(session_socket_drops(id, NULL) == -1);
    assert(sample(id, row4, id.inode + 1, " 90\n") == -1);
    assert(sample(id, row4, id.inode, " 4294967295\n") == UINT32_MAX);
    assert(sample(id, row4, id.inode, "\t 00073 \r\n") == 73);
    const char *bad[] = {
        "\n", " -1\n", " +1\n", " 12x\n", " 4294967296\n", " 18446744073709551616\n", " 9 3\n", " 10"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) assert(sample(id, row4, id.inode, bad[i]) == -1);

    FILE *f = tmpfile();
    assert(f);
    assert(session_socket_id(fileno(f)).inode == 0);
    assert(fprintf(f, "%s%llu 2 0000 74\n", row4, (unsigned long long)id.inode + 1) > 0);
    assert(fprintf(f, "%s%llu 2 0000 0\n", row4, (unsigned long long)id.inode) > 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    assert(session_socket_drops(id, f) == 0);
    assert(close(fd) == 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    assert(session_socket_drops(id, f) == -1);

    int other = socket(AF_INET, SOCK_DGRAM, 0);
    assert(other >= 0);
    if (other != fd) {
        assert(dup2(other, fd) == fd);
        assert(close(other) == 0);
    }
    session_socket_t replacement = session_socket_id(fd);
    assert(replacement.inode && replacement.inode != id.inode);
    assert(fseek(f, 0, SEEK_SET) == 0);
    assert(session_socket_drops(id, f) == -1);
    assert(sample(replacement, row4, replacement.inode, " 7\n") == 7);
    assert(fclose(f) == 0);
    assert(close(fd) == 0);
}

static void test_other_families(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(!session_socket_id(fd).inode);
    assert(close(fd) == 0);
    fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) {
        puts("IPv6 socket unavailable, skipped optional IPv6 case");
        return;
    }
    session_socket_t id = session_socket_id(fd);
    assert(id.inode && id.ipv6);
    assert(sample(id, row6, id.inode, " 456\n") == 456);
    assert(close(fd) == 0);
}
#endif

int main(void) {
    test_delta();
    session_socket_t invalid = session_socket_id(-1);
    assert(!invalid.inode);
    assert(session_socket_drops(invalid, NULL) == -1);
#ifdef __linux__
    test_udp();
    test_other_families();
#else
    session_socket_t fake = { 3, 42, false };
    assert(!session_socket_id(3).inode);
    assert(session_socket_drops(fake, NULL) == -1);
#endif
    puts("socket_x2 PASS");
    return 0;
}
