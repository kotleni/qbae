#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

make -j"$(nproc 2>/dev/null || echo 12)" \
  PLATFORM=mingw32 \
  ARCH=x86_64 \
  CC=x86_64-w64-mingw32-gcc \
  WINDRES=x86_64-w64-mingw32-windres \
  BUILD_CLIENT=1 \
  BUILD_SERVER=1 \
  USE_VULKAN=1 \
  USE_OPENGL=1 \
  USE_RENDERER_DLOPEN=1 \
  RENDERER_DEFAULT=vulkan
