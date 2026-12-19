#!/usr/bin/env bash
# Make the two-file console deployment archive from an existing successful build.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/bld}"
OUT="${1:-$ROOT/ym360-deploy.zip}"
[ -s "$BUILD_DIR/ymusic.xex" ] || { echo "Build first: $BUILD_DIR/ymusic.xex is missing" >&2; exit 2; }
[ -s "$BUILD_DIR/cacert.pem" ] || { echo "Missing CA bundle: $BUILD_DIR/cacert.pem" >&2; exit 2; }
mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
(cd "$BUILD_DIR" && zip -q -j "$OUT" ymusic.xex cacert.pem)
unzip -t "$OUT"
echo "Deployment archive: $OUT"
