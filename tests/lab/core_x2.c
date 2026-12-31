/* Compile with the TV SDK and place next to the packaged module. No console or credentials needed. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "chiaki/core_loader.h"
#include "config/upgrade.h"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef NDEBUG
#error "This test requires assertions enabled"
#endif

static void test_core(void) {
    assert(!session_core_load("."));
    config_host_t fixture = { .is_ps5 = true, .via_psn = true, .addr = "192.0.2.1" };
    assert(!session_core_eligible(&fixture));
    fixture.rp_key[0] = fixture.rp_regist_key[0] = fixture.server_mac[0] = fixture.psn_account_id[0] = 1;
    assert(session_core_eligible(&fixture));
    fixture.addr[0] = 0;
    assert(!session_core_eligible(&fixture));
    const session_core_api_t *module = session_core_local();
    assert(module && session_core_local() == module);
    module->set_ps4(false);
    assert(module->start(NULL, 1080, 60, 15000, 1, NULL, NULL) == IO_ERROR);
    module->stop();
    assert(!module->sleep());
    puts("Core #54 packaged ABI and offline lifecycle passed");
}

static void check_snapshot(const char *original, int expected) {
    int fd = -2;
    assert(upgrade_snapshot(original, &fd) == expected);
    if (expected <= 0) {
        assert(fd == -1);
        return;
    }
    struct stat path, opened;
    assert(fd >= 0 && !lstat(original, &path) && !fstat(fd, &opened));
    assert(S_ISREG(opened.st_mode) && opened.st_dev == path.st_dev && opened.st_ino == path.st_ino);
    assert(lseek(fd, 0, SEEK_CUR) == 0);
    unsigned char first;
    assert(read(fd, &first, 1) == 1 && first == 0);
    assert(!close(fd));
}

static void check_file(const char *path, const struct stat *before, mode_t mode, bool updated) {
    struct stat st;
    assert(!lstat(path, &st) && S_ISREG(st.st_mode) && (st.st_mode & 07777) == mode);
    assert(st.st_dev == before->st_dev && st.st_ino == before->st_ino && st.st_uid == geteuid() && st.st_nlink == 1);
    FILE *in = fopen(path, "r");
    assert(in);
    for (unsigned i = 0; i < 13000; ++i) assert(fgetc(in) == (int)(i % 251));
    if (updated) {
        for (const char *p = "new settings"; *p; ++p) assert(fgetc(in) == *p);
    }
    assert(fgetc(in) == EOF && !ferror(in));
    assert(!fclose(in));
}

static void fixture_path(char *path, const char *dir, const char *name) {
    int n = snprintf(path, PATH_MAX, "%s/%s", dir, name);
    assert(n > 0 && n < PATH_MAX);
}

int main(void) {
    char temp[] = "core-x2.XXXXXX";
    assert(mkdtemp(temp));
    char *home = realpath(temp, NULL);
    assert(home && home[0] == '/');
    assert(!setenv("HOME", home, 1) && !unsetenv("HOTARU_CONFIG_DIR"));
    test_core();

    char dir[PATH_MAX], original[PATH_MAX], backup[PATH_MAX], alias[PATH_MAX];
    fixture_path(dir, home, "conf");
    assert(!mkdir(dir, 0700));
    fixture_path(original, dir, "hotaru.conf");
    fixture_path(backup, dir, "hotaru.conf.before-x2");
    fixture_path(alias, dir, "alias");

    assert(access(original, F_OK) != 0 && access(backup, F_OK) != 0);
    check_snapshot(original, 0);
    FILE *out = fopen(original, "wx");
    assert(out && !fchmod(fileno(out), 0600));
    for (unsigned i = 0; i < 13000; ++i) assert(fputc(i % 251, out) != EOF);
    assert(!fclose(out));
    struct stat src, dst, st;
    assert(!lstat(original, &src));
    assert(!chmod(original, 0775));
    check_snapshot(original, -1);
    assert(lstat(backup, &st) == -1 && errno == ENOENT);
    check_file(original, &src, 0775, false);
    assert(!chmod(original, 0600));
    check_snapshot(original, 1);
    assert(!lstat(backup, &dst) && dst.st_size == 13000 && dst.st_nlink == 1);
    check_file(original, &src, 0600, false);
    check_file(backup, &dst, 0600, false);
    out = fopen(original, "a");
    assert(out);
    assert(fputs("new settings", out) >= 0);
    assert(!fclose(out));

    /* Preserve different live and rollback bytes across repairs and subsequent launches. */
    static const struct {
        mode_t live, saved;
        int expected;
    } cases[] = {
        { 0600, 0600, 2 },  { 0775, 0600, 2 },  { 0600, 0775, 2 },  { 0775, 0775, 2 },
        { 0777, 0600, -1 }, { 0600, 0777, -1 }, { 0775, 0777, -1 }, { 0777, 0775, -1 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        assert(!chmod(original, cases[i].live) && !chmod(backup, cases[i].saved));
        check_snapshot(original, cases[i].expected);
        check_file(original, &src, cases[i].expected == 2 ? 0600 : cases[i].live, true);
        check_file(backup, &dst, cases[i].expected == 2 ? 0600 : cases[i].saved, false);
        if (cases[i].expected == 2) {
            check_snapshot(original, 2);
            check_file(original, &src, 0600, true);
            check_file(backup, &dst, 0600, false);
        }
    }

    /* Even an override pointing at the normal location must disable automatic repair. */
    assert(!chmod(original, 0775) && !chmod(backup, 0775));
    assert(!setenv("HOTARU_CONFIG_DIR", dir, 1));
    check_snapshot(original, -1);
    assert(!unsetenv("HOTARU_CONFIG_DIR"));
    check_file(original, &src, 0775, true);
    check_file(backup, &dst, 0775, false);
    assert(!setenv("HOME", dir, 1));
    check_snapshot(original, -1);
    assert(!setenv("HOME", home, 1));
    check_file(original, &src, 0775, true);
    check_file(backup, &dst, 0775, false);

    const char *paths[] = { original, backup };
    for (size_t i = 0; i < 2; ++i) {
        const char *path = paths[i];
        assert(!link(path, alias));
        check_snapshot(original, -1);
        assert(!unlink(alias));
        check_file(original, &src, 0775, true);
        check_file(backup, &dst, 0775, false);

        assert(!rename(path, alias) && !symlink(alias, path));
        check_snapshot(original, -1);
        assert(!lstat(path, &st) && S_ISLNK(st.st_mode));
        assert(!unlink(path));
        out = fopen(path, "wx");
        assert(out && !fchmod(fileno(out), 0600) && !fclose(out));
        check_snapshot(original, -1);
        assert(!lstat(path, &st) && !st.st_size && (st.st_mode & 07777) == 0600);
        assert(!unlink(path) && !rename(alias, path));
        check_file(original, &src, 0775, true);
        check_file(backup, &dst, 0775, false);
    }
    check_snapshot(original, 2);
    check_file(original, &src, 0600, true);
    check_file(backup, &dst, 0600, false);
    assert(!unlink(backup));
    assert(!symlink(original, backup));
    check_snapshot(original, -1);
    assert(!unlink(backup) && !unlink(original));
    assert(!rmdir(dir) && !rmdir(home));
    free(home);
    puts("Private, exclusive and byte-verified upgrade snapshot passed");
    return 0;
}
