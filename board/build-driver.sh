#!/usr/bin/env bash
# Runs inside the Linux VM. Builds the driver for each kernel named, with extra warnings and the kernel's own checkers.
set -euo pipefail
cd ~/driver
for k in "$@"; do
  mkdir -p ~/out/"$k"
  make -s -C ~/linux-6.18.71 O="$HOME/k/$k" ARCH=arm64 M="$HOME/driver" W=1 C=1 CF=-D__CHECK_ENDIAN__ modules
  cp ./*.ko ~/out/"$k"/
  cp ~/k/"$k"/arch/arm64/boot/Image ~/out/"$k"/
done
~/linux-6.18.71/scripts/checkpatch.pl --no-tree --strict --max-line-length=125 -f firstlight.c | tail -25
