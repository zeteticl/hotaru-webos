/* tests/lab/startup_log.c - controller events, startup metrics and log privacy policy. */
#include "log.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    log_init("capture.log");
    log_msg("gamepad %s: a button is down, grabbed once it is released", "fixture");
    log_msg("gamepad %s: axis off centre, grabbed once it is back", "fixture");
    log_msg("HL pad state=2 elapsed_ms=150 layout=0 live=0");
    log_msg("gamepad grabbed");
    log_msg("HL startup sec=1 rx_mbps=%.4f rx_fps=60 accepted=59 rejects=1 gap_ms=-1 pad=3", 0.2);
    log_msg("HL startup sec=2 note=private");
    log_msg("HL pad state=9 token=123");
    log_lab_metrics(false);
    log_msg("HL startup sec=3 rx_mbps=2");
    log_msg("HL pad state=1 elapsed_ms=450");
    log_msg("gamepad grabbed");
    log_close();

    FILE *f = fopen("capture.log", "r");
    assert(f);
    char line[600];
    unsigned ready = 0, waiting = 0, samples = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "gamepad grabbed")) ready++;
        if (strstr(line, "HL pad state=2 elapsed_ms=150")) waiting++;
        if (strstr(line, "HL startup sec=1 rx_mbps=0.2000 rx_fps=60 accepted=59 rejects=1 gap_ms=-1 pad=3")) samples++;
        assert(!strstr(line, "fixture") && !strstr(line, "private") && !strstr(line, "token="));
        assert(!strstr(line, "sec=3 ") && !strstr(line, "state=1 "));
    }
    assert(!ferror(f) && ready == 1 && waiting == 1 && samples == 1);
    fclose(f);
    puts("Startup telemetry, exact grab event and metrics opt-out passed");
}
