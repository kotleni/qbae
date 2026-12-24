#!/usr/bin/env bash

make -j12 \
  ARCH=x86_64 \
  BUILD_CLIENT=1 \
  BUILD_SERVER=1 \
  USE_VULKAN=1 \
  USE_OPENGL=0 \
  USE_RENDERER_DLOPEN=0 \
  RENDERER_DEFAULT=vulkan

