#!/usr/bin/env bash
# Builds QEMU 11.2 with the camera inside it. Called by build.sh, which fetches the source.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); jobs=${JOBS:-3}
cache=${CACHE:-$HOME/Library/Caches/first-light}; version=11.2.0
make -s -C "$here/.." build/libcamchip.a
cd "$cache"
[ -d qemu-$version ] || tar xf qemu-$version.tar.xz

src=$cache/qemu-$version
cp "$here"/qemu/flcam.c "$here"/../chip/model/camchip.h "$src/hw/misc/"
cp "$here"/qemu/flcam.h "$src/include/hw/misc/"
python3 - "$src" "$cache/chip/lib" <<'PY'
import pathlib
import sys

src, lib = pathlib.Path(sys.argv[1]), sys.argv[2]


def edit(name, *changes):
    path = src / name
    text = path.read_text()
    if "flcam" in text.lower():
        return
    for old, new in changes:
        assert old in text, (name, old)
        text = text.replace(old, new, 1)
    path.write_text(text)


edit("hw/arm/virt.c",
     ('#include "hw/char/pl011.h"\n', '#include "hw/char/pl011.h"\n#include "hw/misc/flcam.h"\n'),
     ("    machine_class_allow_dynamic_sysbus_dev(mc, TYPE_RAMFB_DEVICE);\n",
      "    machine_class_allow_dynamic_sysbus_dev(mc, TYPE_RAMFB_DEVICE);\n    machine_class_allow_dynamic_sysbus_dev(mc, TYPE_FLCAM);\n"))
edit("hw/core/sysbus-fdt.c",
     ('#include "hw/display/ramfb.h"\n', '#include "hw/display/ramfb.h"\n#include "hw/misc/flcam.h"\n'),
     ("static int no_fdt_node(", """/* Tells Linux where the camera is. This is what a board's device tree file would say. */
static int add_flcam_node(SysBusDevice *sbdev, void *opaque)
{
    PlatformBusFDTData *data = opaque;
    uint64_t base = platform_bus_get_mmio_addr(data->pbus, sbdev, 0);
    int irq = platform_bus_get_irqn(data->pbus, sbdev, 0) + data->irq_start;
    g_autofree char *node = g_strdup_printf("%s/camera@%" PRIx64, data->pbus_node_name, base);

    qemu_fdt_add_subnode(data->fdt, node);
    qemu_fdt_setprop_string(data->fdt, node, "compatible", "firstlight,camera");
    qemu_fdt_setprop_sized_cells(data->fdt, node, "reg", 1, base, 1, 0x1000);
    qemu_fdt_setprop_cells(data->fdt, node, "interrupts", GIC_FDT_IRQ_TYPE_SPI, irq, GIC_FDT_IRQ_FLAGS_LEVEL_HI);
    qemu_fdt_setprop(data->fdt, node, "dma-coherent", NULL, 0);
    return 0;
}

static int no_fdt_node("""),
     ("    TYPE_BINDING(TYPE_RAMFB_DEVICE, no_fdt_node),\n",
      "    TYPE_BINDING(TYPE_RAMFB_DEVICE, no_fdt_node),\n    TYPE_BINDING(TYPE_FLCAM, add_flcam_node),\n"))
meson = src / "hw/misc/meson.build"
if "flcam" not in meson.read_text():
    meson.write_text(meson.read_text() + f"""
flchip = declare_dependency(link_args: ['{lib}/libcamchip.a', '-lc++'])
system_ss.add(when: 'CONFIG_ARM_VIRT', if_true: [files('flcam.c'), flchip])
""")
PY
mkdir -p qemu-build && cd qemu-build
[ -f build.ninja ] || nice ../qemu-$version/configure --target-list=aarch64-softmmu --without-default-features --enable-tcg --enable-hvf --enable-slirp \
  --enable-fdt --disable-docs --disable-werror --enable-virtfs
rm -f qemu-system-aarch64 qemu-system-aarch64-unsigned  # relink even if only the Verilog changed
nice ninja -j"$jobs" qemu-system-aarch64
