#!/usr/bin/env bash
# Runs inside the Linux VM. Builds kernels from one source tree into ~/k/{normal,rt,debug}.
set -euo pipefail
cd ~
if [ ! -f .packages-camera ]; then
  sudo apt-get update -qq
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq build-essential flex bison bc libssl-dev libelf-dev xz-utils cpio kmod rsync \
    python3 mmdebstrap v4l-utils sparse device-tree-compiler dt-schema e2fsprogs >/dev/null
  touch .packages-camera
fi
[ -d linux-6.18.71 ] || tar xf linux-6.18.71.tar.xz
cd linux-6.18.71
for k in "$@"; do
  out=~/k/$k; mkdir -p "$out"
  if [ ! -f "$out/.config" ]; then
    make -s O="$out" ARCH=arm64 defconfig virt.config
    extra=(~/board/kernel.config); [ -f ~/board/kernel-$k.config ] && extra+=(~/board/kernel-$k.config)
    scripts/kconfig/merge_config.sh -m -O "$out" "$out/.config" "${extra[@]}" >/dev/null
    make -s O="$out" ARCH=arm64 olddefconfig
    grep -q '^CONFIG_VIDEOBUF2_DMA_CONTIG=y' "$out/.config" || { echo "video buffers are not switched on"; exit 1; }
  fi
  nice -n 15 make -s O="$out" ARCH=arm64 -j3 Image modules_prepare
  cp "$out/vmlinux.symvers" "$out/Module.symvers"  # our driver only uses what is built in, so no other modules are needed
  echo "built $k: $(ls -la "$out/arch/arm64/boot/Image" | awk '{print $5}')"
done
