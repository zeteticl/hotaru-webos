#include "upgrade.h"
#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool copy_and_verify(int src, int dst, off_t size) {
    char buf[4096], check[sizeof(buf)];
    off_t used = 0;
    while (used < size) {
        ssize_t n = read(src, buf, sizeof(buf));
        if (n <= 0 || used + n > size || write(dst, buf, (size_t)n) != n) return false;
        used += n;
    }
    if (fsync(dst) || lseek(src, 0, SEEK_SET) || lseek(dst, 0, SEEK_SET)) return false;
    for (;;) {
        ssize_t n = read(src, buf, sizeof(buf));
        if (n < 0 || read(dst, check, sizeof(check)) != n || memcmp(buf, check, (size_t)n)) return false;
        if (n == 0) return true;
    }
}

int upgrade_snapshot(const char *file) {
    char dst[PATH_MAX];
    int n = snprintf(dst, sizeof(dst), "%s.before-x2", file);
    if (n < 0 || (size_t)n >= sizeof(dst)) return -1;
    struct stat st;
    int src = open(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (src < 0) return errno == ENOENT ? 0 : -1;
    if (fstat(src, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 1024 * 1024) {
        close(src);
        return -1;
    }
    int fd = open(dst, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        int exists = errno == EEXIST;
        close(src);
        if (exists && !lstat(dst, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077) &&
            st.st_size > 0 && st.st_nlink == 1)
            return 2;
        return -1;
    }
    bool ok = copy_and_verify(src, fd, st.st_size);
    if (close(fd)) ok = false;
    close(src);
    if (!ok) unlink(dst); /* Only the incomplete file we created with O_EXCL. */
    return ok ? 1 : -1;
}
#else
int upgrade_snapshot(const char *file) {
    (void)file;
    return 0;
}
#endif
