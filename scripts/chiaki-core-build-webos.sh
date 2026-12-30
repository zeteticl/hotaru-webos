#!/usr/bin/env bash
# scripts/chiaki-core-build-webos.sh - stage the optional LAN adapter without downloading dependencies.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
: "${CHIAKI_CORE_SOURCE:?Set CHIAKI_CORE_SOURCE to the local chiaki-ng-core checkout}"
: "${ZIG_DIR:?Set ZIG_DIR to an unpacked Zig distribution}"
sdk=${TOOLCHAIN_DIR:-${WEBOS_SDK:-$HOME/webos-sdk}/arm-webos-linux-gnueabi_sdk-buildroot}
sysroot=${WEBOS_SYSROOT:-$sdk/arm-webos-linux-gnueabi/sysroot}
deps=${CHIAKI_LIB_STAGING:-$root/out/chiaki-lib-staging}
build=${CORE_BUILD_DIR:-$root/out/chiaki-core-webos}
mkdir -p "$build/bin"
build=$(cd "$build" && pwd)
zig=$(cd "$ZIG_DIR" && pwd)
prefix=$sdk/bin/arm-webos-linux-gnueabi-

# Use the exact tree, irrespective of the caller's working tree or current branch.
# Never patch the original checkout. Include the patch hash in the private build path.
LIBCHIAKING_COMMIT=4e685d3f1cf3fc4cf0e1dcb80d5bafe230bd0d94
patch="$root/patches/core-quality.patch"
key=$(sha256sum "$patch" | cut -d' ' -f1)
src="$build/source-$LIBCHIAKING_COMMIT-$key"
if [ ! -e "$src" ]; then
    stage=$(mktemp -d "$build/core-tree.XXXXXXXX")
    git -C "$CHIAKI_CORE_SOURCE" archive "$LIBCHIAKING_COMMIT" | tar -x -C "$stage"
    GIT_CEILING_DIRECTORIES="$build" git -C "$stage" apply "$patch"
    mv -T "$stage" "$src"
fi
test -f "$src/cmake/ChiakiNg.cmake"
GIT_CEILING_DIRECTORIES="$build" git -C "$src" apply --reverse --check "$patch"
CHIAKI_CORE_SOURCE="$src"

# Keep CMake's compiler probes and the actual build on the same soft-float ABI.
for tool in cc c++ ar ranlib; do
    {
        printf '#!/usr/bin/env bash\nexec %q %s' "$zig/zig" "$tool"
        case "$tool" in
            cc|c++) printf ' -target arm-linux-gnueabi.2.12 -mcpu=cortex_a7' ;;
        esac
        printf ' "$@"\n'
    } > "$build/bin/zig-$tool"
    chmod +x "$build/bin/zig-$tool"
done

export ZIG_GLOBAL_CACHE_DIR="$build/zig-global" ZIG_LOCAL_CACHE_DIR="$build/zig-local"
export PKG_CONFIG_LIBDIR="$deps/lib/pkgconfig"
unset PKG_CONFIG_PATH
notices="$zig/LICENSE;$zig/lib/libcxx/LICENSE.TXT;$zig/lib/libcxxabi/LICENSE.TXT;$zig/lib/libunwind/LICENSE.TXT"
# Include the distribution's glibc notices as well as the static C++ runtime.
notices="$notices;$zig/lib/libc/glibc/LICENSES"
lgpl=${LGPL_LICENSE_FILE:-/usr/share/common-licenses/LGPL-2.1}
if [ -f "$lgpl" ]; then
    notices="$notices;$lgpl"
fi
cmake -S "$root/cmake/core" -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING="${BUILD_TESTING:-OFF}" \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=armv7l \
    -DCMAKE_C_COMPILER="$build/bin/zig-cc" -DCMAKE_CXX_COMPILER="$build/bin/zig-c++" \
    -DCMAKE_AR="$build/bin/zig-ar" -DCMAKE_RANLIB="$build/bin/zig-ranlib" \
    -DCMAKE_READELF="${READELF:-${prefix}readelf}" -DCMAKE_NM="${NM:-${prefix}nm}" \
    -DCMAKE_FIND_ROOT_PATH="$deps" -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY -DWEBOS_SYSROOT="$sysroot" \
    -DCHIAKI_CORE_SOURCE="$CHIAKI_CORE_SOURCE" -DCHIAKI_LIB_STAGING="$deps" \
    -DLIBCHIAKING_COMMIT="${LIBCHIAKING_COMMIT:-}" \
    -DCORE_OPENSSL_LICENSE="$deps/licenses/openssl.txt" -DCORE_CURL_LICENSE="$deps/licenses/curl.txt" \
    -DCORE_RUNTIME_LICENSES="$notices" -DCMAKE_INSTALL_PREFIX="$build/staging"
cmake --build "$build" --parallel "${JOBS:-4}"
cmake --install "$build"
echo "HOTARU_CORE_STAGING=$build/staging"
