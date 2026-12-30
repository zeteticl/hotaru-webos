#pragma once

/* Before X2 first reads a Lab X file, keep one owner-only, local copy next to it.
 * Return 1 on creation, 2 if already backed up, 0 on a clean install, -1 on error. */
int upgrade_snapshot(const char *file);
