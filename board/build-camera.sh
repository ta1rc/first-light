#!/usr/bin/env bash
# Runs inside the Linux VM. Builds the camera program for the board. It is the same source that runs on the laptop.
set -euo pipefail
cd ~/media; mkdir -p ~/out
g++ -std=c++20 -O3 -mcpu=cortex-a76 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror -Wno-psabi -static-libstdc++ -static-libgcc \
  camera.cpp h264.cpp source_v4l2.cpp -o ~/out/camera
ls -la ~/out/camera
