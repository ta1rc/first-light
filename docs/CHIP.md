# The camera chip: programmer's manual

Everything a driver writer needs. The chip is in [`chip/rtl`](../chip/rtl), the driver in [`driver/firstlight.c`](../driver/firstlight.c).

## What it does

The chip takes raw pixels from an image sensor, turns them into a finished picture, and writes it to memory. Software gives it empty
buffers and gets full ones back.

```mermaid
flowchart LR
    S[Sensor<br>10-bit RGGB] --> B[Black level,<br>white balance] --> D[Demosaic<br>3x3] --> M[Colour matrix] --> G[Gamma] --> Y[YCbCr<br>4:2:0] --> F[Two FIFOs] --> A[AXI4 writer] --> R[(Memory)]
    Q1[Queue of empty buffers] --> A
    A --> Q2[Queue of finished buffers] --> I[Interrupt]
```

- One pixel per clock, always. A sensor cannot be asked to wait, so nothing before the FIFOs can stall.
- Output is NV12: a plane of brightness, then a plane of colour at half the size in both directions. BT.601, limited range.
- Pictures are up to 1280 pixels wide.

## Rules for software

1. **A buffer belongs to the chip from `PUSH` until its cookie appears in `DONE`.** The chip reports a buffer only after memory has answered
   for every byte sent to it. After that it never touches the buffer again.
2. **Clear the interrupt first, then collect.** Write the bits you saw to `IRQ_STATUS`, then read `DONE` until it says empty. The other order
   can lose a picture that finishes in between.
3. **Settings may be changed at any time.** Black level, gains, matrix and gamma are copied when a picture begins, so none is ever torn.
4. **Size and stride only change while the chip is off** (`ENABLE` = 0 and `BUSY` = 0). Writes at other times are ignored.
5. **To stop:** write `ENABLE` = 0, wait until `BUSY` = 0, then take your buffers back. A picture in progress is reported as `STOPPED`.
   Buffers still in the queue are kept; `RESTART` empties both queues.
6. **If `BUSY` does not go away,** a write to memory never got its answer. `RESTART` is the way out, and those buffers are not safe to free
   unless the bus is known to be idle.

## Registers

32 bits, little endian. Unlisted addresses read as 0 and ignore writes.

| Address | Name | Access | Meaning |
|---|---|---|---|
| `0x00` | `ID` | R | `0x464C434D`, "FLCM" |
| `0x04` | `VERSION` | R | `0x00010000` |
| `0x08` | `CTRL` | RW | bit 0 `ENABLE`, bit 1 colour bars instead of the sensor's pixels, bit 2 skip gamma, bit 31 `RESTART` (clears itself; settings stay, queues and counters do not) |
| `0x0C` | `STATUS` | R | bit 0 `BUSY`, bits 6:4 how many more buffers fit in the queue |
| `0x10` | `IRQ_STATUS` | R, W1C | bit 0 a buffer is finished, bit 1 a picture began, bit 2 a picture was dropped because no buffer was waiting |
| `0x14` | `IRQ_ENABLE` | RW | the same bits |
| `0x18` | `SIZE` | RW | height in 27:16 (even), width in 11:0 (a multiple of 16, at most 1280) |
| `0x1C` | `STRIDE` | RW | bytes from one line to the next, a multiple of 128 |
| `0x20` `0x24` | `Y_LO` `Y_HI` | W | where the brightness plane goes, a multiple of 128 |
| `0x28` `0x2C` | `C_LO` `C_HI` | W | where the colour plane goes, a multiple of 128 |
| `0x30` | `PUSH` | W | queues the addresses above, with a cookie in 7:0. Ignored if the queue is full. |
| `0x34` | `DONE` | R | the oldest finished buffer: bit 31 valid, 7:0 cookie, and what went wrong (below) |
| `0x38` | `DONE_FRAME` | R | its frame number, counting dropped ones |
| `0x3C` | `POP` | W | removes it |
| `0x40` | `FRAMES` | R | pictures begun by the sensor since the chip was enabled |
| `0x44` | `DROPPED` | R | how many of them had no buffer |
| `0x48` | `BLACK` | RW | what the sensor sends in the dark, 64 after reset |
| `0x4C` `0x50` `0x54` | `GAIN_R` `GAIN_G` `GAIN_B` | RW | 256 is 1.0, up to 4095 |
| `0x58` to `0x78` | `MATRIX` | W | nine signed 12-bit numbers, row by row, 256 is 1.0 |
| `0x80` `0x84` `0x88` | `SUM_R` `SUM_G` `SUM_B` | R | light in the last picture, black level removed, before white balance |
| `0x8C` | `CLIPPED` | R | how many of its pixels were too bright to measure |

Errors in `DONE`:

| Bit | Name | The buffer is incomplete because |
|---|---|---|
| 8 | `OVERFLOW` | memory was too slow, and the FIFOs ran over |
| 9 | `REFUSED` | memory answered a write with an error |
| 10 | `SHORT` | the sensor stopped, or began again, before the last line |
| 11 | `STOPPED` | software switched the chip off |

After any error the chip writes no more of that picture, and starts the next one normally.

### The sensor

On a real board the sensor would be reached over I2C. Here its registers are in the same window, which is a simplification.

| Address | Name | Meaning |
|---|---|---|
| `0x100` | `SENSOR_ID` | `0x5E45` |
| `0x104` | `STREAM` | 1 sends pictures |
| `0x108` | `EXPOSURE` | microseconds |
| `0x10C` | `GAIN` | 256 is 1.0, up to 16.0 |
| `0x110` | `RATE` | pictures per second, 5 to 60 |
| `0x114` | `SENSOR_SIZE` | read only: height in 31:16, width in 15:0 |

## The memory side

AXI4, write channels only, 128 bits wide. Bursts of up to eight beats, one at a time. Because addresses and strides are multiples of 128
bytes, no burst can cross a 4 KB page, which AXI forbids.

The brightness FIFO holds 2 KB and the colour FIFO 1 KB. At 640 pixels a line that is about three lines of patience before `OVERFLOW`.

## Starting it

```
CTRL = RESTART
SIZE = 480 << 16 | 640;  STRIDE = 640
for each buffer: Y_LO, Y_HI, C_LO, C_HI, then PUSH = cookie
IRQ_ENABLE = 7
CTRL = ENABLE
STREAM = 1
```

## On an FPGA

[`chip/fpga.sh`](../chip/fpga.sh) places and routes the chip for a Lattice ECP5-85, a part found on hobby boards, with open tools (Yosys and nextpnr).

| Lookup tables | Registers | Block RAMs | Multipliers | Clock, slowest and fastest of three placements |
|---:|---:|---:|---:|---:|
| 3,777 (4%) | 3,384 (4%) | 15 (7%) | 19 (12%) | 72.6 to 75.4 MHz |

The first version reached 58 MHz. The report showed why: gamma's block RAM fed a multiplier with no register between them. One register
fixed it, and the golden-model tests proved that no output bit changed.

This is a tool's estimate. **The chip has not run on a real FPGA.** It would also need a separate clock for the sensor, which this one does not have.
