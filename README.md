# First Light

A video camera, built from the chip up. The camera chip is in Verilog, and I also did its Linux driver, the H.264 encoder and the video call that sends the picture.

![Live picture on the left, and on the right one bar per picture showing where its time went](docs/screen.jpg)

There's a [one-minute film](docs/film.mp4) if you'd rather watch than read. The name is what astronomers call the first picture from a new telescope.

## Why

I wanted to know what really happens between light hitting a sensor and a picture showing up on someone else's screen. Usually you work on one piece of that
and import the rest, so I tried to do every piece.

I don't have a camera board, so the chip runs inside QEMU. It's the actual Verilog, not a C imitation of it, and the emulated ARM board around it boots a normal
Linux 6.18. As far as the driver can tell, it's talking to hardware.

```mermaid
flowchart LR
    subgraph board[Emulated ARM board]
        S[Sensor<br>simulated] -->|raw pixels| C[Camera chip<br>Verilog]
        C -->|DMA + interrupt| D[V4L2 driver<br>C]
        D -->|no copying| E[H.264 encoder<br>C++20, NEON]
        E --> N[RTP / SIP]
    end
    N -->|a bad network,<br>if you want one| V[Viewer<br>C++] --> B[Browser]
    N --> P[Any SIP video phone]
```

From light to the viewer takes about **43 ms**, and 33 of those are just the sensor sending its lines.

## Try it

You need a Mac with Apple silicon. The quick version runs the same Verilog, but skips the emulated board:

```bash
brew install uv verilator
./run.sh                 # then open http://localhost:8420
```

For the full thing, with Linux and the driver, you have to build three kernels and QEMU once. That's about an hour and 8 GB:

```bash
brew install lima ninja pkgconf glib pixman
board/build.sh
./run.sh board
```

Then start pressing buttons. "See what it sees" shows the raw sensor data before the chip has touched it. "My webcam" swaps the table for your own camera, and that video
never leaves your computer.

![Raw sensor data: every pixel only saw red, green or blue](docs/raw.jpg)

## Breaking it

This was the most interesting part. Every button on the page breaks something real while a call is running. I timed how long the picture needed to come back, five tries each:

| What breaks | Why it survives | Back after (worst try) |
|---|---|---|
| Sensor cable cut mid-picture | The chip marks the picture as short and waits for a whole one | 47 ms (49) |
| Sensor goes silent | The driver keeps its buffers and waits | 96 ms (102) |
| Memory stops answering | The chip drops what doesn't fit and reports it | 69 ms (71) |
| Memory refuses writes | Damaged pictures never reach the encoder | 54 ms (56) |
| Camera unplugged | The program reopens it, and the call stays up | 131 ms (135) |
| Interrupts get lost | A watchdog in the driver goes and looks | never frozen for more than 224 ms |
| Power pulled | Linux boots and the viewer calls again | first picture 0.22 s after power on |

![The page's own report of what just happened](docs/story.jpg)

## How do I know it works?

I made both sides of almost everything here, so they could easily agree with each other and both be wrong. So each part gets checked by something separate, and wherever possible by a tool other people wrote:

- **Chip:** every output byte has to match a separate NumPy model of the same maths.
- **Driver:** passes `v4l2-compliance` (57 of 57, no warnings). I also killed, unplugged and suspended it mid-stream on a kernel with KASAN and lockdep switched on.
- **Encoder:** FFmpeg has to decode each picture to exactly the bytes the encoder expected, even when pictures go missing.
- **Call:** [baresip](https://github.com/baresip/baresip), an ordinary softphone, can ring the camera and see the video.
- **Packet parsing:** fuzzed with random and damaged packets, with the memory checks on.

## Numbers

Measured on an M2 laptop with [`tests/measure.py`](tests/measure.py), at 640x480 and 30 fps. The raw results are in [`docs/measured.json`](docs/measured.json).

| | Median | 99% are below |
|---|---:|---:|
| Sensor readout | 32.9 ms | 33.7 ms |
| Linux and the driver | < 0.1 ms | 1.0 ms |
| Encoder | 4.7 ms | 5.8 ms |
| Network (cable) | 5.4 ms | 8.6 ms |
| **Total** | **43.1 ms** | **46.6 ms** |

The browser needs about 1 ms more to draw it. The display itself isn't counted.

**Compared with x264.** At the same quality, my encoder needs 27% more bits than x264's default preset (baseline, tuned for low delay) and 26% fewer than its fastest one. I only use one motion vector
per 16x16 block, and I think that's most of the gap.

**Real-time kernel.** With both of the board's CPUs kept busy, PREEMPT_RT barely changed the median. The longest wait inside Linux went from 222 ms down to 3 ms, though. It's a rare event:
one picture out of 2,444 on the normal kernel.

**The idea that didn't pay off.** When a packet is lost, the usual fix is to send a big fresh picture. My encoder can instead continue from an older picture that the viewer
still has. I expected that to be the big win and designed the encoder around it. Then I added spare packets, and they turned out to do most of the work:

| Network | Frozen per minute | With fresh pictures instead |
|---|---:|---:|
| Busy café (5% loss, 30 ms, 2.5 Mbit/s) | 5.1 s | 5.3 s |
| Far away (3% loss, 100 ms, 2 Mbit/s) | 4.9 s | 5.3 s |
| In a lift (15% loss, 50 ms, 0.8 Mbit/s) | 23.0 s | 23.9 s |
| Speed drops from 3 to 0.5 Mbit/s | 1.2 s | 2.5 s |

![The busy café, live](docs/cafe.jpg)

It only really helps when the speed suddenly drops. And yes, calling from a lift is still terrible.

**On an FPGA.** Yosys and nextpnr say the chip would take 4% of the logic on a Lattice ECP5-85 and run at 72 to 75 MHz. I haven't put it on one.

## What it can't do

- It has never run on real hardware. The sensor, the light and the bad networks are all simulated, so don't read the timings as what a phone would do.
- No audio, one call at a time, and no encryption. Keep it on a network you trust.
- 640x480 only. The chip supports widths up to 1280, but simulating that is too slow for 30 fps.
- A normal phone gets a fixed 800 kbit/s. The spare packets and repairs only work with my viewer.

## Finding your way around

- [`chip/rtl`](chip/rtl) is the Verilog, and [`docs/CHIP.md`](docs/CHIP.md) is its register manual
- [`driver/firstlight.c`](driver/firstlight.c) is the Linux driver
- [`media`](media) has the encoder, RTP, SIP and everything about surviving packet loss
- [`board`](board) is the QEMU device, the kernel configs and the boot script
- [`scene`](scene) is a small ray tracer that draws the table
- [`app`](app) is the web page
- [`docs/DESIGN.md`](docs/DESIGN.md) has the decisions, the bugs that took a while to find, and what I'd do differently

`./run.sh test` runs all the tests (needs ffmpeg). `tests/get-phone.sh` adds the softphone, and `chip/fpga.sh` gives the FPGA estimate.
