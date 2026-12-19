#!/bin/bash
# Полная сборка окружения для Yandex Music клиента на Xbox 360 (xsdk)
set -euo pipefail
log() { echo "[setup $(date '+%H:%M:%S')] $*"; }

# Stage 0: host packages do NOT survive a sandbox reset — reinstall every run.
log "STAGE 0/5: host packages"
sudo apt-get update -qq
sudo apt-get install -y -qq build-essential libgmp-dev libmpfr-dev libmpc-dev \
  cmake ninja-build zip zstd python3 git curl ca-certificates >/dev/null
log "packages ok"

if [ ! -f "$HOME/xsdk/cmake/xsdk.cmake" ]; then
  log "xsdk source is missing; cloning it"
  git clone --depth 1 https://github.com/xenosworks/xsdk.git "$HOME/xsdk"
fi

log "STAGE 1/5: toolchain (GCC 15.3 + binutils + newlib) — long"
# The live toolchain exceeds the chat snapshot, so it lives packed: restore it on demand. The build.sh stamps
# live under a 'build' dir the snapshot drops, so the installed binary itself is the only reliable marker.
if [ ! -x "$HOME/xsdk-gcc/bin/powerpc-xsdk-elf-gcc" ] && [ -f "$HOME/xsdk-gcc.tar.zst" ]; then
  log "restoring toolchain from xsdk-gcc.tar.zst"
  tar -I zstd -xf "$HOME/xsdk-gcc.tar.zst" -C "$HOME"
fi
if [ -x "$HOME/xsdk-gcc/bin/powerpc-xsdk-elf-gcc" ]; then
  log "toolchain: $($HOME/xsdk-gcc/bin/powerpc-xsdk-elf-gcc --version | head -1)"
else
  cd ~/xsdk
  chmod +x tools/toolchain/build.sh || true
  PREFIX=$HOME/xsdk-gcc WORK=$HOME/xsdk-gcc-work JOBS=$(nproc) bash tools/toolchain/build.sh
fi
log "toolchain done: $($HOME/xsdk-gcc/bin/powerpc-xsdk-elf-gcc --version | head -1)"

log "STAGE 2/5: glslang-xenon"
if [ -x "$HOME/xsdk-gcc/bin/glslang" ]; then
  log "glslang: already built"
else
  if [ ! -d "$HOME/glslang-xenon" ]; then
    git clone --depth 1 --branch xenon https://github.com/xenosworks/glslang-xenon.git "$HOME/glslang-xenon"
  fi
  cd "$HOME/glslang-xenon"
  if [ ! -d External/spirv-tools ]; then
    python3 update_glslang_sources.py
  fi
  # 'bld' instead of 'build': snapshot rules silently drop directories named 'build'.
  cmake -S . -B bld -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=ON \
    -DSPIRV_SKIP_EXECUTABLES=ON -DGLSLANG_TESTS=OFF
  cmake --build bld
  cp bld/StandAlone/glslang "$HOME/xsdk-gcc/bin/"
  "$HOME/xsdk-gcc/bin/glslang" --version | head -1
  # The binary lives in the toolchain prefix now; sources and build tree are re-fetchable.
  rm -rf bld External
  log "glslang done"
fi

log "STAGE 3/5: xsdk (libxsdk.a + xost)"
cd ~/xsdk
make -j"$(nproc)"
log "xsdk done"

log "STAGE 4/5: mbedtls-xenon"
# Snapshots prune random files out of restored trees (missing .git, missing 3rdparty/p256-m):
# if the checkout is broken, re-clone it whole.
if [ ! -f "$HOME/mbedtls-xenon/3rdparty/p256-m/CMakeLists.txt" ]; then
  rm -rf "$HOME/mbedtls-xenon"
fi
if [ ! -d "$HOME/mbedtls-xenon" ]; then
  git clone --depth 1 https://github.com/xenosworks/mbedtls-xenon.git "$HOME/mbedtls-xenon"
  git -C "$HOME/mbedtls-xenon" submodule update --init || true
fi
cmake -S "$HOME/mbedtls-xenon" -B "$HOME/mbedtls-xenon/build-xsdk" -GNinja \
  -DCMAKE_TOOLCHAIN_FILE="$HOME/xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DCMAKE_INSTALL_PREFIX="$HOME/xsdk-prefix"
cmake --build "$HOME/mbedtls-xenon/build-xsdk"
cmake --install "$HOME/mbedtls-xenon/build-xsdk"
log "mbedtls done"

log "STAGE 5/5: curl-xenon"
if [ ! -d "$HOME/curl-xenon" ]; then
  git clone --depth 1 https://github.com/xenosworks/curl-xenon.git "$HOME/curl-xenon"
fi
cmake -S "$HOME/curl-xenon" -B "$HOME/curl-xenon/build-xsdk" -GNinja \
  -DCMAKE_TOOLCHAIN_FILE="$HOME/xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
  -DCURL_BUILD_TESTING=OFF \
  -DBUILD_EXAMPLES=OFF \
  -DMbedTLS_DIR="$HOME/xsdk-prefix/lib/cmake/MbedTLS"
cmake --build "$HOME/curl-xenon/build-xsdk"
log "curl done"

log "ALL DONE"
