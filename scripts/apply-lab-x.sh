#!/usr/bin/env bash
# Apply only to a fresh, disposable lib/ copy. Leave the pinned submodule pristine.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
copy="$(cd "${1:?missing chiaki build directory}" && pwd -P)"
if [ -e "$copy/.git" ] || [ "$copy" = "$root/chiaki-ng" ] || [ -L "$copy/lib" ]; then
    echo "Expected a separate build copy of lib/" >&2
    exit 1
fi
# Do not let Git discover the enclosing Hotaru worktree and skip the patch paths.
export GIT_CEILING_DIRECTORIES
GIT_CEILING_DIRECTORIES="$(dirname "$copy")"
git -C "$copy" apply "$root/patches/chiaki-lab-x.patch"
grep -Fq 'chiaki_lab_mode(void)' "$copy/lib/include/chiaki/packetstats.h"
