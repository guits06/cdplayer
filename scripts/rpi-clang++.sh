#!/usr/bin/env bash
set -euo pipefail

SYSROOT="${RPI_SYSROOT:-/opt/rpi-sysroot}"
exec clang++ \
  --target=aarch64-linux-gnu \
  --sysroot="$SYSROOT" \
  -fuse-ld=lld \
  --gcc-install-dir="$SYSROOT/usr/lib/gcc/aarch64-linux-gnu/14" \
  -isystem "$SYSROOT/usr/include/c++/14" \
  -isystem "$SYSROOT/usr/include/aarch64-linux-gnu/c++/14" \
  -isystem "$SYSROOT/usr/include/aarch64-linux-gnu" \
  -L"$SYSROOT/usr/lib/aarch64-linux-gnu" \
  -L"$SYSROOT/lib/aarch64-linux-gnu" \
  "$@"
