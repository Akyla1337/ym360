#!/usr/bin/env bash
# Configure and build ym360 with the Xenia/xsdk PowerPC toolchain.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
XSDK_ROOT="${XSDK_ROOT:-$HOME/xsdk}"
XSDK_TOOLCHAIN="${XSDK_TOOLCHAIN:-$HOME/xsdk-gcc}"
MBEDTLS_XENON_DIR="${MBEDTLS_XENON_DIR:-$(dirname "$ROOT")/mbedtls-xenon}"
CURL_XENON_DIR="${CURL_XENON_DIR:-$(dirname "$ROOT")/curl-xenon}"
BUILD_DIR="${BUILD_DIR:-$ROOT/bld}"

for bin in cmake ninja; do
  command -v "$bin" >/dev/null 2>&1 || { echo "Missing required tool: $bin" >&2; exit 2; }
done
[ -f "$XSDK_ROOT/cmake/xsdk.cmake" ] || { echo "Missing xsdk toolchain file: $XSDK_ROOT/cmake/xsdk.cmake" >&2; exit 2; }
[ -x "$XSDK_TOOLCHAIN/bin/powerpc-xsdk-elf-gcc" ] || { echo "Missing PowerPC compiler: $XSDK_TOOLCHAIN/bin/powerpc-xsdk-elf-gcc" >&2; exit 2; }
[ -f "$XSDK_ROOT/build/libxsdk.a" ] || { echo "Missing $XSDK_ROOT/build/libxsdk.a; build/install xsdk first" >&2; exit 2; }
[ -d "$MBEDTLS_XENON_DIR" ] || { echo "Missing mbedtls-xenon source: $MBEDTLS_XENON_DIR" >&2; exit 2; }
[ -d "$CURL_XENON_DIR" ] || { echo "Missing curl-xenon source: $CURL_XENON_DIR" >&2; exit 2; }

cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$XSDK_ROOT/cmake/xsdk.cmake" \
  -DXSDK_TOOLCHAIN="$XSDK_TOOLCHAIN" \
  -DMBEDTLS_XENON_DIR="$MBEDTLS_XENON_DIR" \
  -DCURL_XENON_DIR="$CURL_XENON_DIR" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "$BUILD_DIR"
printf '\nBuilt title: %s/ymusic.xex\nRuntime CA bundle: %s/cacert.pem\n' "$BUILD_DIR" "$BUILD_DIR"
