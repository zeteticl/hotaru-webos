/* Compile with the TV SDK and place next to the packaged module. No console or credentials needed. */
#include "chiaki/core_loader.h"
#include "config/upgrade.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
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

    const char *original = "upgrade-test.conf";
    const char *backup = "upgrade-test.conf.before-x2";
    assert(access(original, F_OK) != 0 && access(backup, F_OK) != 0);
    assert(upgrade_snapshot(original) == 0);
    FILE *out = fopen(original, "w");
    assert(out);
    for (unsigned i = 0; i < 13000; ++i) fputc(i % 251, out);
    assert(!fclose(out));
    assert(upgrade_snapshot(original) == 1);
    struct stat st;
    assert(!stat(backup, &st) && (st.st_mode & 0777) == 0600 && st.st_size == 13000);
    out = fopen(original, "a");
    assert(out);
    fputs("new settings", out);
    assert(!fclose(out));
    assert(upgrade_snapshot(original) == 2);
    FILE *in = fopen(backup, "r");
    assert(in);
    for (unsigned i = 0; i < 13000; ++i) assert(fgetc(in) == (int)(i % 251));
    assert(fgetc(in) == EOF && !ferror(in));
    assert(!fclose(in));
    assert(!unlink(backup));
    assert(!symlink(original, backup));
    assert(upgrade_snapshot(original) == -1);
    assert(!unlink(backup) && !unlink(original));
    puts("Private, exclusive and byte-verified upgrade snapshot passed");
    return 0;
}
