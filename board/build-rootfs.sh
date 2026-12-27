#!/usr/bin/env bash
# Runs inside the Linux VM. Makes the disk the board starts from: Debian 13 with camera and Wi-Fi tools, nothing else.
set -euo pipefail
cd ~; mkdir -p out
sudo rm -rf root rootfs.ext4
sudo mmdebstrap --variant=minbase --architectures=arm64 --include=v4l-utils,iproute2,iputils-ping,iw,hostapd,wpasupplicant,kmod,procps,strace,rt-tests \
  --dpkgopt='path-exclude=/usr/share/man/*' --dpkgopt='path-exclude=/usr/share/doc/*' --dpkgopt='path-exclude=/usr/share/locale/*' trixie root >/dev/null
sudo mkdir -p root/share; sudo install -m755 ~/board/init root/sbin/fl-init
size=$(( $(sudo du -sm root | cut -f1) + 80 ))
truncate -s ${size}M rootfs.ext4; sudo mke2fs -q -t ext4 -O ^has_journal -d root rootfs.ext4
sudo rm -rf root; mv rootfs.ext4 out/; ls -la out/rootfs.ext4
