#ifndef HOTARU_CORE_LOADER_H
#define HOTARU_CORE_LOADER_H

#include "core_bridge.h"

typedef struct {
    __typeof__(&core_set_ps4) set_ps4;
    __typeof__(&core_read_target) read_target;
    __typeof__(&core_start) start;
    __typeof__(&core_stop) stop;
    __typeof__(&core_input) pad;
    __typeof__(&core_pin) pin;
    __typeof__(&core_rest) sleep;
} session_core_api_t;

/* Main thread only. Keep the module resident across sessions. */
const session_core_api_t *session_core_load(const char *base_dir);
const session_core_api_t *session_core_local(void);
bool session_core_eligible(const config_host_t *host);

#endif
