/*
 * The camera as software sees it: the Verilog chip, an image sensor in front of it, and a scene in front of that.
 * QEMU uses this to put the camera on an emulated board. The tests and the no-emulator mode use it directly.
 */
#ifndef CAMCHIP_H
#define CAMCHIP_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- The scene: a file that both sides map into memory. Pictures start at FL_WORLD_PIXELS, 8-bit RGB. */
#define FL_WORLD_MAGIC 0x4C574F52u /* "RWOL" */
#define FL_WORLD_SLOTS 3
#define FL_WORLD_PIXELS 8192
#define FL_WORLD_LOG 64

enum fl_fault { FL_LOSE_IRQ, FL_STALL_BUS, FL_REFUSE_BUS, FL_SENSOR_CUT, FL_SENSOR_DEAD, FL_FAULTS };

struct fl_shot { /* one frame of the sensor, on the clock of the host */
    uint32_t frame, scene;
    uint64_t start_ns, end_ns;
};

struct fl_world {
    uint32_t magic, width, height;
    uint32_t latest;               /* which slot holds the newest whole picture */
    uint32_t scene[FL_WORLD_SLOTS]; /* the number of the picture in each slot */
    float lamp[3];                 /* colour and brightness of the light, 1.0 is normal daylight */
    float noise;
    int32_t fault_ms[FL_FAULTS];   /* somebody writes a time here; the chip counts it down */
    uint32_t started;              /* sensor frames so far; log[(started - 1) % FL_WORLD_LOG] is the newest */
    uint32_t pad;
    struct fl_shot log[FL_WORLD_LOG];
    uint8_t raw_wanted, raw_ready, pad2[6]; /* set raw_wanted to get one raw frame after the pictures */
};

/* ---- The chip */
typedef struct fl_chip fl_chip;
/* Writes one burst to memory. Returns false if the bus refused. */
typedef bool (*fl_write)(void *opaque, uint64_t addr, const void *data, uint32_t bytes);

fl_chip *fl_new(fl_write write, void *opaque);
void fl_free(fl_chip *c);
uint32_t fl_read(fl_chip *c, uint32_t addr);
void fl_store(fl_chip *c, uint32_t addr, uint32_t value);
bool fl_irq(fl_chip *c);

/* Test access: drives the pins directly. Each entry is pixel | line valid << 10 | frame valid << 11. */
void fl_pins(fl_chip *c, const uint16_t *signal, uint32_t clocks);
/* How memory behaves: chance in 256 of being ready on a clock, clocks before it answers, and a burst number to refuse (or -1). */
void fl_memory(fl_chip *c, uint32_t ready, uint32_t delay, int32_t refuse);

/* ---- The sensor. Registers from 0x100, which a real board would reach over I2C. */
#define FL_SENSOR_ID 0x100       /* reads 0x5E45 */
#define FL_SENSOR_STREAM 0x104   /* 1 = send pictures */
#define FL_SENSOR_EXPOSURE 0x108 /* microseconds, up to one frame */
#define FL_SENSOR_GAIN 0x10C     /* 256 = 1.0, up to 16.0 */
#define FL_SENSOR_RATE 0x110     /* pictures per second, 5 to 60 */
#define FL_SENSOR_SIZE 0x114     /* height << 16 | width */

bool fl_attach(fl_chip *c, const char *world); /* false if the file is missing or wrong */
/* Lets this much time pass. Call it often. */
void fl_advance(fl_chip *c, uint64_t nanoseconds);

#ifdef __cplusplus
}
#endif
#endif
