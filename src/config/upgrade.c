/* config/upgrade.c - check both private files before loading the original. */
#include "upgrade.h"
#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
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

/* Verify the descriptor and the path together. The pairing and the backup
 * may intentionally have different ages and contents. Never overwrite either. */
static bool same_file(int fd, const char *path, struct stat *st) {
    struct stat named;
    return fstat(fd, st) == 0 && S_ISREG(st->st_mode) && st->st_uid == geteuid() && st->st_nlink == 1 &&
           st->st_size > 0 && st->st_size <= 1024 * 1024 && lstat(path, &named) == 0 && st->st_dev == named.st_dev &&
           st->st_ino == named.st_ino && st->st_mode == named.st_mode;
}

static bool private_mode(mode_t mode) { return !(mode & 07077) && (mode & S_IRUSR); }

/* The observed webOS change affected both files in HOME/conf. Never repair
 * arbitrary config overrides, fallback directories or unrelated file modes. */
static bool default_pair(const char *file) {
    const char *home = getenv("HOME"), *override = getenv("HOTARU_CONFIG_DIR");
    if (!home || *home != '/' || (override && *override)) return false;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/conf/hotaru.conf", home);
    if (n < 0 || (size_t)n >= sizeof(path) || strcmp(file, path) != 0) return false;
    *strrchr(path, '/') = '\0';
    struct stat dir;
    return lstat(path, &dir) == 0 && S_ISDIR(dir.st_mode) && dir.st_uid == geteuid();
}

static bool tighten(int fd, const char *path, const struct stat *before) {
    struct stat st;
    if (!same_file(fd, path, &st) || st.st_mode != before->st_mode || st.st_size != before->st_size) return false;
    if (private_mode(st.st_mode)) return true;
    return (st.st_mode & 07777) == 0775 && fchmod(fd, 0600) == 0 && same_file(fd, path, &st) &&
           (st.st_mode & 07777) == 0600 && st.st_size == before->st_size;
}

static bool existing_pair(int src, const char *file, int copy, const char *dst) {
    struct stat a, b;
    if (!same_file(src, file, &a) || !same_file(copy, dst, &b) || (a.st_dev == b.st_dev && a.st_ino == b.st_ino))
        return false;
    if (private_mode(a.st_mode) && private_mode(b.st_mode)) return true;
    if ((!private_mode(a.st_mode) && (a.st_mode & 07777) != 0775) ||
        (!private_mode(b.st_mode) && (b.st_mode & 07777) != 0775) || !default_pair(file))
        return false;
    /* Validate both before changing either. Never widen permissions on error. */
    return tighten(src, file, &a) && tighten(copy, dst, &b);
}

int upgrade_snapshot(const char *file, int *out_fd) {
    *out_fd = -1;
    char dst[PATH_MAX];
    int n = snprintf(dst, sizeof(dst), "%s.before-x2", file);
    if (n < 0 || (size_t)n >= sizeof(dst)) return -1;
    int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    int src = open(file, flags);
    if (src < 0) return errno == ENOENT ? 0 : -1;
    struct stat st, other;
    int result = -1;
    if (!same_file(src, file, &st)) goto done;
    int copy = open(dst, flags);
    if (copy >= 0) {
        if (existing_pair(src, file, copy, dst)) result = 2;
        close(copy);
    } else if (errno == ENOENT && private_mode(st.st_mode)) {
        int fd = open(dst, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) goto done;
        bool ok = copy_and_verify(src, fd, st.st_size);
        if (ok && same_file(fd, dst, &other) && private_mode(other.st_mode) && other.st_size == st.st_size) result = 1;
        if (result < 0) {
            struct stat created, named;
            if (fstat(fd, &created) == 0 && lstat(dst, &named) == 0 && created.st_dev == named.st_dev &&
                created.st_ino == named.st_ino)
                unlink(dst);
        }
        close(fd);
    }
done:
    if (result > 0 && same_file(src, file, &st) && private_mode(st.st_mode) && lseek(src, 0, SEEK_SET) == 0) {
        *out_fd = src;
        return result;
    }
    close(src);
    return -1;
}
#else
int upgrade_snapshot(const char *file, int *out_fd) {
    (void)file;
    *out_fd = -1;
    return 0;
}
#endif
