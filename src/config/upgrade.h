#pragma once

/* Before X2 first reads a Lab X file, keep one owner-only, local copy next to it.
 * Return 1 on creation, 2 if already backed up, 0 on a clean install, -1 on error. */
/* Success (1 or 2) transfers the checked read descriptor at offset zero to the caller.
 * On the TV, a known 0775 permission reset is repaired only on the default, verified pair. */
int upgrade_snapshot(const char *file, int *out_fd);
