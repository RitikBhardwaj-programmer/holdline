#!/bin/sh
# Build and run the qnx/common unit tests on the host (AC9).
# Needs any C17 gcc or clang. On Windows: MSYS2 gcc from Git Bash.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
out="$root/build/host"
mkdir -p "$out"
# SAN=1 adds UBSan (Linux/WSL gcc or clang; MSYS2 MinGW has no libubsan).
san=""
if [ "${SAN:-0}" = 1 ]; then
    san="-fsanitize=undefined -fno-sanitize-recover=undefined"
fi
# shellcheck disable=SC2086
${CC:-gcc} -std=c17 -Wall -Wextra -Werror -Wconversion -Wno-sign-conversion \
    -O2 $san \
    -o "$out/test_common" \
    "$root/qnx/tests/test_common.c" \
    "$root/qnx/common/clamp.c" \
    "$root/qnx/common/druglib.c" \
    "$root/qnx/common/state.c" \
    "$root/qnx/common/jitter.c" \
    "$root/qnx/common/json.c" 2>&1 || {
    echo "build failed" >&2
    exit 1
}
"$out/test_common"
