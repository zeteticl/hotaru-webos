/* Test-only. Forbid loading a real media library on any host. */
#pragma once
#include <stddef.h>

enum { RTLD_NOW = 1, RTLD_LOCAL = 2 };
static inline void *dlopen(const char *name, int flags) {
    (void)name;
    (void)flags;
    return NULL;
}
static inline void *dlsym(void *lib, const char *name) {
    (void)lib;
    (void)name;
    return NULL;
}
static inline int dlclose(void *lib) {
    (void)lib;
    return 0;
}
static inline const char *dlerror(void) { return "library unavailable"; }
