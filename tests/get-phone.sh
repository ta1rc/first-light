#!/usr/bin/env bash
# baresip is an ordinary softphone written by other people. The Homebrew package has no video decoder, so this builds that
# one module from its source. Needs: brew install baresip ffmpeg libpng
set -euo pipefail
version=$(brew list --versions baresip | cut -d' ' -f2); cache=${CACHE:-$HOME/Library/Caches/first-light}/baresip
mkdir -p "$cache"; cd "$cache"
[ -d "baresip-$version" ] || curl -fsSL "https://github.com/baresip/baresip/archive/refs/tags/v$version.tar.gz" | tar xz
include=(-I"$(brew --prefix libre)/include/re" -I"$(brew --prefix libre)/include" -I"$(brew --prefix baresip)/include")
build() { (cd "baresip-$version/modules/$1" && clang -shared -undefined dynamic_lookup -O2 -DMOD_NAME="\"$1\"" "${include[@]}" $(pkg-config --cflags --libs $2) ./*.c -o "$cache/$1.so"); }
build avcodec "libavcodec libavutil"
build snapshot libpng
