/*
 * The First Light camera on an emulated board. The logic is the Verilog in chip/rtl, not a copy of it. This file only
 * connects it to QEMU: registers, one interrupt, writes to memory, and the passing of time.
 *
 * The chip runs in a thread of its own, as real hardware runs beside the processor. Lock order: never wait for QEMU's big
 * lock while holding the chip.
 *
 *   -device firstlight,world=FILE
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/flcam.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "camchip.h"

OBJECT_DECLARE_SIMPLE_TYPE(FlCam, FLCAM)

struct FlCam {
    SysBusDevice parent;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUBH *irq_changed;
    QemuThread thread;
    char *world;
    QemuMutex lock; /* the chip, and line */
    fl_chip *chip;
    bool line;      /* the interrupt as the processor sees it */
    int hands;      /* how many processors are waiting for the lock */
};

static bool bus_write(void *opaque, uint64_t addr, const void *data, uint32_t bytes)
{
    return dma_memory_write(&address_space_memory, addr, data, bytes, MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

/*
 * The chip takes its lock ten thousand times a second, and an ordinary lock lets it win every time. So a processor that
 * wants a register first raises a hand, and the chip waits until no hand is up.
 */
static void chip_lock(FlCam *s)
{
    qatomic_inc(&s->hands);
    qemu_mutex_lock(&s->lock);
    qatomic_dec(&s->hands);
}

static uint64_t reg_read(void *opaque, hwaddr addr, unsigned size)
{
    FlCam *s = FLCAM(opaque);
    uint32_t value;

    chip_lock(s);
    value = fl_read(s->chip, addr);
    qemu_mutex_unlock(&s->lock);
    return value;
}

/* Runs under QEMU's big lock, which interrupt lines need. */
static void update_irq(void *opaque)
{
    FlCam *s = FLCAM(opaque);
    bool level;

    chip_lock(s);
    s->line = level = fl_irq(s->chip);
    qemu_mutex_unlock(&s->lock);
    qemu_set_irq(s->irq, level);
}

static void reg_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    FlCam *s = FLCAM(opaque);

    chip_lock(s);
    fl_store(s->chip, addr, value);
    qemu_mutex_unlock(&s->lock);
    update_irq(s);
}

static const MemoryRegionOps reg_ops = {
    .read = reg_read,
    .write = reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void *chip_thread(void *opaque)
{
    FlCam *s = FLCAM(opaque);
    int64_t last = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool changed;

    rcu_register_thread(); /* so that guest memory cannot disappear under a write */
    for (;;) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), done = 0;

        /* Small steps, so that the processor never waits long for a register. */
        for (now = MIN(now - last, 20 * SCALE_MS); done < now; done += 100 * SCALE_US) {
            while (qatomic_read(&s->hands)) {
                cpu_relax();
            }
            WITH_QEMU_LOCK_GUARD(&s->lock) {
                fl_advance(s->chip, MIN(100 * SCALE_US, now - done));
                /* Compare with what the processor sees, not with the last step: it may have cleared the line since. */
                changed = fl_irq(s->chip) != s->line;
            }
            if (changed) {
                qemu_bh_schedule(s->irq_changed);
            }
        }
        last = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - last > 40 * SCALE_MS ? qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) : last + now;
        g_usleep(500);
    }
    return NULL;
}

static void flcam_realize(DeviceState *dev, Error **errp)
{
    FlCam *s = FLCAM(dev);

    qemu_mutex_init(&s->lock);
    s->chip = fl_new(bus_write, s);
    if (!s->world || !fl_attach(s->chip, s->world)) {
        error_setg(errp, "firstlight: cannot use world=%s as a scene", s->world ?: "(none)");
        return;
    }
    memory_region_init_io(&s->mmio, OBJECT(s), &reg_ops, s, "firstlight", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->irq_changed = qemu_bh_new(update_irq, s);
    qemu_thread_create(&s->thread, "camera chip", chip_thread, s, QEMU_THREAD_DETACHED);
}

static const Property flcam_properties[] = {
    DEFINE_PROP_STRING("world", FlCam, world),
};

static void flcam_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->desc = "First Light camera (Verilog)";
    dc->realize = flcam_realize;
    dc->user_creatable = true;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_props(dc, flcam_properties);
}

static const TypeInfo flcam_info = {
    .name = TYPE_FLCAM,
    .parent = TYPE_DYNAMIC_SYS_BUS_DEVICE,
    .instance_size = sizeof(FlCam),
    .class_init = flcam_class_init,
};

static void flcam_register(void)
{
    type_register_static(&flcam_info);
}
type_init(flcam_register)
