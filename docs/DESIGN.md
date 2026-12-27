# Design notes

Why things are the way they are, the bugs that taught me something, and what I'd do differently. The chip has [its own manual](CHIP.md).

## Who checks what

I made the chip *and* its driver, the encoder *and* the viewer, so they could agree with each other and all be wrong. Each one is checked
by something from outside, except the chip, which is checked against a second model of the same maths.

| Part | Judge |
|---|---|
| Chip | A model of the same picture maths in NumPy ([`tests/golden.py`](../tests/golden.py)), which must agree on every byte |
| Driver | `v4l2-compliance`, the Linux media project's own test, and a kernel built to report memory errors, races on locks and sleeping in the wrong place |
| Encoder | FFmpeg must decode every picture to exactly the bytes the encoder believes it sent |
| Call | baresip, an ordinary softphone |
| Parsers | Random and damaged packets, with memory checks switched on |

## Decisions

**The chip is Verilog, not a C model.** QEMU devices are usually written in C. Here QEMU runs the Verilog itself, translated to C++ by
Verilator. The driver therefore meets the real chip's timing: interrupts that arrive between two register reads, writes still on their
way when software says stop. A C model would have behaved more politely and hidden bugs. LiteX has
[connected QEMU to simulated Verilog](https://enjoy-digital.github.io/posts/qemu-litex-cosim/) too.

**The chip runs in its own thread.** At first it ran on QEMU's main loop and the board froze whenever the chip was busy. A real chip does
not stop the processor either.

**Pictures are never copied on their way to the encoder.** The driver hands out the memory the chip wrote (`mmap`), and the encoder reads it there.

**One thread in the camera program.** It waits with `poll` for whichever comes first: a picture, a packet, a command, or the moment to send
the next packet. No locks, so no deadlocks and nothing to forget.

**Protocol code has no sockets and no clock.** Time is a number that comes in. So the tests play forty-second calls over terrible networks
in five seconds, and the same call twice gives the same result.

**The encoder can take a picture back.** `encode()` changes nothing and `accept()` makes it real. If a picture comes out too big for the network,
it is thrown away and tried again smaller. The idea comes from [Salsify](https://www.usenix.org/conference/nsdi18/presentation/fouladi) (Stanford, 2018).

**After a loss, build on an old picture.** The usual answer to a lost packet is to send a whole new picture, which is large and arrives when the
network is at its worst. This encoder remembers the last 16 pictures, and the viewer says which one it has. The next picture is then
described by its difference from that one.

**Nothing broken is ever shown.** The driver marks damaged pictures, the camera program does not encode them, and the viewer only releases a
picture if everything it is based on was released too. The price is that the picture sometimes stands still.

**The laptop mode is the same project without the emulator.** It runs the same Verilog in a thread of the camera program, so anyone can try it
after installing three tools.

## How a picture survives a bad network

1. Packets are spread over time, because a burst fills the queue of a slow link.
2. If packets get lost, spare ones go along. A spare is the XOR of a group, so any one missing packet of that group can be rebuilt without asking.
3. If that is not enough, the viewer asks for the packet again, as long as the answer would still be useful.
4. If it is too late, the camera builds the next picture on one the viewer has.
5. If the packets begin to wait in a queue somewhere, the camera sends less. Loss alone is no reason to: on radio, packets get lost at any speed.

## What went wrong

**A lock that was too fast to share.** Pictures took 158 ms instead of 45. I suspected macOS of delaying timers to save power, measured it, and was
wrong. The chip's thread took its lock ten thousand times a second, and each time it was back before the waiting thread had woken up. Now whoever wants
the lock raises a hand first, and the chip waits until no hand is up. Median delay: 43 ms.

**Interrupts that disappeared.** The code asked "has the interrupt line changed since my last step?" But the processor could clear the line
in between, and the next picture's interrupt looked like no change. The right question is "does the line differ from what the processor sees?"
The driver's watchdog had hidden this bug by rescuing the pictures, and its counter gave it away.

**A driver that locked itself out.** The driver used one lock for the camera and for its controls. Work done while holding it for the camera needed a
control, and waited for ever for a lock it already had. The controls now have their own.

**Repeating made it worse.** On a link that suddenly became slow, the viewer asked for everything it missed, the camera sent it all again, and that filled the
link for good. Now repeats have a budget, packets nobody needs any more are not repeated, and a repair empties the queue first.

**A longer road looked like a queue.** When every packet suddenly took 50 ms more, the camera thought the link was full and slowed down again and again. But a
queue shrinks when you send less, and a longer road does not. If the delay stays level for a second and a half, it is now taken as the new normal.

**Coloured edges.** Sharp black and white lines came out with rainbow edges. That was no bug in the chip: each pixel sees one colour only, and detail
finer than a pixel fools it. Real cameras put a slightly blurring filter in front of the sensor, so the scene got one too.

**The picture was blue, and so was the test.** Auto white balance assumed that an average scene is grey. My table is mostly blue wall and brown wood. It now looks
for the brightest things that are nearly white, and only falls back to the average when there are none.

**The test that failed now and then was right.** A page that opened within half a second of another one stayed black. The camera allows two fresh starts a second
and simply ignored a request that came sooner, so the second page waited for ever. Now such a request is answered late instead of never.

**The first program must never end.** Switching the board off crashed its kernel now and then: my start-up script finished before the power went,
and Linux treats that as a disaster.

## What the measurements changed

**Building on an old picture matters less than I expected.** I had read that this is the big win, and built the project around it. Once spare packets existed, most
losses never reached that stage. In the café and far away it saves almost nothing. When a link suddenly drops to a sixth of its speed, it halves the
time the picture stands still. The table is in the README.

**The kernel is not where the time goes.** Three quarters of the delay is the sensor sending its lines one after another. Linux needs a fraction of a millisecond.

## What I would change

- **Encode while the picture is still arriving.** The encoder waits for the whole picture, 33 ms. With one slice per few lines, encoding and sending could
  begin after two. This is the only change left that would cut the delay a lot.
- **More motion shapes in the encoder.** It uses one motion vector for each 16x16 block. Smaller shapes are most of what x264 does better here.
- **A sensor on I2C** with a driver of its own, as Linux expects, instead of registers in the chip's window.
- **An IOMMU.** The chip can write anywhere in memory. The driver is careful, but hardware that enforces it is better.
- **Encrypt the call.** Video travels in the open (RTP, not SRTP), so this belongs on a trusted network only.
