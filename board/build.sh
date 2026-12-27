#!/usr/bin/env bash
# Builds everything the emulated board needs: three Linux kernels, a small disk, the driver, the camera program, and QEMU
# with the camera chip inside it. The first time takes about an hour and 8 GB; after that only what changed is built.
#
#   board/build.sh                  everything
#   board/build.sh driver camera    only these parts (kernels, disk, driver, camera, qemu)
#
# Linux has to be compiled on Linux, so that happens in a small virtual machine called "first-light", which is switched
# off again at the end. "limactl delete first-light" removes it.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); cache=${CACHE:-$HOME/Library/Caches/first-light}
linux=6.18.71; linux_sum=d11c81147c62c5e79497a5b21c53e157cc76ffca768b677f52d8433664896536
qemu=11.2.0; qemu_sum=baae6eac4a6dbeffaff194e23f0fe7f72514480071bb2d0f0e9b70c3b4aaded5
parts=" ${*:-kernels disk driver camera qemu} "; wants() { [[ $parts == *" $1 "* ]]; }

for tool in limactl verilator ninja pkgconf; do
  command -v $tool >/dev/null || { echo "$tool is missing. Install: brew install lima verilator ninja pkgconf glib pixman"; exit 1; }
done
get() {  # address, checksum
  local file=$cache/${1##*/}
  [ -f "$file" ] || { echo "downloading ${1##*/}"; curl -fL# "$1" -o "$file.part" && mv "$file.part" "$file"; }
  echo "$2  $file" | shasum -a 256 -c - >/dev/null || { echo "$file is not the file it should be. Delete it and try again."; exit 1; }
}
mkdir -p "$cache/share"/{normal,rt,debug}

if wants kernels || wants disk || wants driver || wants camera; then
  limactl list -q 2>/dev/null | grep -qx first-light ||
    limactl create --tty=false --name=first-light --cpus=${JOBS:-3} --memory=4 --disk=14 --mount-none template:debian-13
  limactl start --tty=false first-light >/dev/null 2>&1
  trap 'limactl stop first-light >/dev/null 2>&1' EXIT
  inside() { limactl shell --workdir / first-light bash -lc "cd && $1"; }
  inside 'rm -rf board media; mkdir -p board driver media'
  limactl copy "$here"/*.sh "$here"/*.config "$here"/init first-light:board/ >/dev/null
  limactl copy "$here"/../driver/{firstlight.c,Kbuild} first-light:driver/ >/dev/null
  limactl copy "$here"/../media/*.{hpp,cpp} first-light:media/ >/dev/null
  if wants kernels; then
    if ! inside '[ -d linux- ]'; then
      get https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$linux.tar.xz $linux_sum
      limactl copy "$cache/linux-$linux.tar.xz" first-light: >/dev/null
    fi
    inside 'bash board/build-kernels.sh normal rt debug'
  fi
  if wants disk; then
    inside 'bash board/build-rootfs.sh'
    limactl copy first-light:out/rootfs.ext4 "$cache/rootfs.ext4" >/dev/null
  fi
  if wants kernels || wants driver; then
    inside 'bash board/build-driver.sh normal rt debug'
    for k in normal rt debug; do limactl copy first-light:out/$k/{Image,firstlight.ko} "$cache/share/$k/" >/dev/null; done
  fi
  if wants camera; then
    inside 'bash board/build-camera.sh'
    limactl copy first-light:out/camera "$cache/share/camera" >/dev/null
  fi
fi
if wants qemu; then
  get https://download.qemu.org/qemu-$qemu.tar.xz $qemu_sum
  "$here/build-qemu.sh"
fi
echo "The board is ready: ./run.sh board"
