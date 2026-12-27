"""The Verilog chip, pin by pin. Every picture is compared with golden.py bit for bit."""

import numpy as np
import pytest

from app.chip import Chip, World
from tests.golden import develop

ID, CTRL, STATUS, IRQ, IRQ_ENABLE, SIZE, STRIDE = 0x00, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C
Y_LO, C_LO, PUSH, DONE, DONE_FRAME, POP, FRAMES, DROPPED = 0x20, 0x28, 0x30, 0x34, 0x38, 0x3C, 0x40, 0x44
BLACK, GAINS, MATRIX, SUMS, CLIPPED = 0x48, 0x4C, 0x58, 0x80, 0x8C
VALID, OVERFLOW, REFUSED, SHORT, STOPPED = 1 << 31, 1 << 8, 1 << 9, 1 << 10, 1 << 11
rng = np.random.default_rng(7)


@pytest.fixture
def chip():
    c = Chip()
    yield c
    c.close()


def signal(raw, gap=24, before=8, after=None, lines=None):
    """A frame as it appears on the sensor's pins."""
    h, w = raw.shape
    fv, lv = 1 << 11, 1 << 10
    out = np.full((h, w + gap), fv, np.uint16)
    out[:, :w] = raw | fv | lv
    after = w + 600 if after is None else after
    return np.concatenate([np.zeros(16, np.uint16), np.full(before, fv), out[:lines].ravel(), np.full(after, fv), np.zeros(600, np.uint16)])


def setup(chip, w, h, stride=None):
    chip[SIZE], chip[STRIDE] = h << 16 | w, stride or (w + 127) // 128 * 128
    chip[IRQ_ENABLE] = 7
    return chip[STRIDE]


def push(chip, at, height, cookie):
    chip[Y_LO], chip[C_LO], chip[PUSH] = chip.BASE + at, chip.BASE + at + chip[STRIDE] * height, cookie


def planes(chip, at, w, h):
    stride = chip[STRIDE]
    y = chip.memory[at : at + stride * h].reshape(h, stride)[:, :w]
    c = chip.memory[at + stride * h : at + stride * h * 3 // 2].reshape(h // 2, stride)[:, :w]
    return y, c


def test_registers(chip):
    assert chip[ID] == 0x464C434D
    chip[SIZE] = 480 << 16 | 645
    assert chip[SIZE] == 480 << 16 | 640  # widths are whole 16-byte words
    chip[SIZE] = 480 << 16 | 2000
    assert chip[SIZE] == 480 << 16 | 640  # too wide for the line memory: refused
    chip[CTRL] = 1
    chip[SIZE] = 100 << 16 | 64
    assert chip[SIZE] == 480 << 16 | 640  # not while running


@pytest.mark.parametrize("w,h", [(16, 2), (48, 6), (128, 32), (208, 30), (640, 16), (1280, 4)])
def test_picture_matches_golden_model(chip, w, h):
    setup(chip, w, h)
    for trial in range(4):
        raw = rng.integers(0, 1024, (h, w))
        gains = rng.integers(200, 900, 3).tolist()
        matrix = rng.integers(-300, 700, 9).tolist()
        linear = trial == 3
        chip[BLACK] = 60 + trial
        for i, g in enumerate(gains):
            chip[GAINS + 4 * i] = g
        for i, m in enumerate(matrix):
            chip[MATRIX + 4 * i] = m
        chip[CTRL] = 1 | linear << 2
        push(chip, 0, h, trial)
        chip.pins(signal(raw))
        assert chip[DONE] == VALID | trial and chip[DONE_FRAME] == trial and chip.irq
        chip[POP] = 1
        for got, want in zip(planes(chip, 0, w, h), develop(raw, 60 + trial, gains, matrix, linear), strict=True):
            np.testing.assert_array_equal(got, want)


def test_real_memory_is_slow_and_irregular(chip):
    w, h = 128, 64
    setup(chip, w, h)
    chip[CTRL] = 1
    for trial, (ready, delay) in enumerate([(200, 3), (90, 20), (140, 60)]):
        chip.slow_memory(ready, delay)
        raw = rng.integers(0, 1024, (h, w))
        push(chip, 0, h, trial)
        chip.pins(signal(raw, gap=200))
        assert chip[DONE] == VALID | trial
        chip[POP] = 1
        np.testing.assert_array_equal(planes(chip, 0, w, h)[0], develop(raw)[0])


def test_every_byte_is_written_once_and_nothing_else(chip):
    w, h = 208, 30
    stride = setup(chip, w, h)
    chip[CTRL] = 1
    push(chip, 4096, h, 0)
    chip.pins(signal(rng.integers(0, 1024, (h, w))))
    seen = np.zeros(len(chip.memory), int)
    for start, size in chip.writes:
        seen[start : start + size] += 1
        assert start // 4096 == (start + size - 1) // 4096  # AXI forbids bursts across a 4 KB page
    want = np.zeros_like(seen)
    for line in range(h * 3 // 2):
        want[4096 + line * stride : 4096 + line * stride + w] = 1
    np.testing.assert_array_equal(seen, want)


def test_memory_too_slow_marks_the_frame(chip):
    w, h = 640, 64
    setup(chip, w, h)
    chip[CTRL] = 1
    chip.slow_memory(4, 200)
    push(chip, 0, h, 9)
    chip.pins(signal(rng.integers(0, 1024, (h, w))))
    chip.slow_memory()
    chip.pins(np.zeros(3000, np.uint16))
    assert chip[DONE] & VALID and chip[DONE] & OVERFLOW
    chip[POP] = 1
    raw = rng.integers(0, 1024, (h, w))
    push(chip, 0, h, 10)
    chip.pins(signal(raw))
    assert chip[DONE] == VALID | 10  # and the next one is fine
    np.testing.assert_array_equal(planes(chip, 0, w, h)[1], develop(raw)[1])


def test_refused_write_marks_the_frame(chip):
    setup(chip, 128, 32)
    chip[CTRL] = 1
    chip.slow_memory(refuse=5)
    push(chip, 0, 32, 1)
    chip.pins(signal(rng.integers(0, 1024, (32, 128))))
    assert chip[DONE] == VALID | REFUSED | 1
    assert len(chip.writes) == 5  # it stopped at the first refusal


def test_cable_pulled_in_the_middle(chip):
    setup(chip, 128, 32)
    chip[CTRL] = 1
    push(chip, 0, 32, 1)
    chip.pins(signal(rng.integers(0, 1024, (32, 128)), lines=20))
    assert chip[DONE] == VALID | SHORT | 1


def test_buffer_is_not_given_back_while_a_write_is_on_its_way(chip):
    setup(chip, 128, 32)
    chip[CTRL] = 1
    chip.slow_memory(delay=100_000)  # memory took the data and has not answered
    push(chip, 0, 32, 1)
    chip.pins(signal(rng.integers(0, 1024, (32, 128)), lines=20))
    chip[CTRL] = 0
    assert chip[STATUS] & 1 and not chip[DONE] & VALID
    chip.pins(np.zeros(100_000, np.uint16))
    assert not chip[STATUS] & 1 and chip[DONE] & (VALID | STOPPED) == VALID | STOPPED


def test_no_empty_buffer_drops_the_frame_and_says_so(chip):
    setup(chip, 64, 16)
    chip[CTRL] = 1
    raw = rng.integers(0, 1024, (16, 64))
    chip.pins(signal(raw))
    assert (chip[FRAMES], chip[DROPPED], chip[DONE]) == (1, 1, 0) and chip[IRQ] == 4
    push(chip, 0, 16, 3)
    chip.pins(signal(raw))
    assert chip[DONE] == VALID | 3 and chip[DONE_FRAME] == 1  # the number shows that one is missing


def test_queue_keeps_order_and_refuses_a_fifth(chip):
    setup(chip, 64, 16)
    for cookie in range(5):
        push(chip, 0x10000 * cookie, 16, cookie)
    assert chip[STATUS] >> 4 == 0
    chip[CTRL] = 1
    raws = rng.integers(0, 1024, (4, 16, 64))
    for raw in raws:
        chip.pins(signal(raw))
    for cookie, raw in enumerate(raws):
        assert chip[DONE] == VALID | cookie
        chip[POP] = 1
        np.testing.assert_array_equal(planes(chip, 0x10000 * cookie, 64, 16)[0], develop(raw)[0])
    assert chip[DONE] == 0


def test_settings_never_change_in_the_middle_of_a_picture(chip):
    setup(chip, 64, 16)
    chip[CTRL] = 1
    push(chip, 0, 16, 0)
    raw = rng.integers(0, 1024, (16, 64))
    pins = signal(raw)
    cut = 16 + 8 + 88 * 7 + 70  # between two lines
    chip.pins(pins[:cut])
    chip[GAINS] = 1000
    chip.pins(pins[cut:])
    np.testing.assert_array_equal(planes(chip, 0, 64, 16)[1], develop(raw)[1])


def test_interrupt_that_arrives_while_the_last_is_cleared_is_kept(chip):
    """Clears the interrupt on every possible clock around the end of a frame. It must be seen again each time."""
    setup(chip, 16, 2)
    chip[CTRL] = 1
    raw = rng.integers(0, 1024, (2, 16))
    pins = signal(raw)
    for cut in range(60, 200):
        push(chip, 0, 2, 0)
        chip.pins(pins[:cut])
        early = chip[DONE] & VALID
        chip[IRQ] = 1
        chip.pins(pins[cut:])
        assert chip[IRQ] & 1 or early, cut
        assert chip[DONE] & VALID
        chip[IRQ] = 7
        chip[POP] = 1


def test_light_meters(chip):
    setup(chip, 64, 16)
    chip[CTRL] = 1
    push(chip, 0, 16, 0)
    raw = rng.integers(0, 1024, (16, 64))
    chip.pins(signal(raw))
    light = np.maximum(raw - 64, 0)
    sums = [light[::2, ::2].sum(), light[::2, 1::2].sum() + light[1::2, ::2].sum(), light[1::2, 1::2].sum()]
    assert [chip[SUMS + 4 * i] for i in range(3)] == sums and chip[CLIPPED] == (raw >= 1020).sum()


def test_colour_bars(chip):
    setup(chip, 640, 32)
    chip[CTRL] = 3
    push(chip, 0, 32, 0)
    chip.pins(signal(np.zeros((32, 640), int)))
    y, _ = planes(chip, 0, 640, 32)
    bars = [int(y[10, 64 * i + 30]) for i in range(8)]
    assert bars == sorted(bars, reverse=True) and bars[0] > 180 and bars[7] == 16


def test_whole_camera_sees_the_scene(chip, tmp_path):
    """Sensor and chip together, with the settings the driver starts with: grey must come out grey, red must come out red."""
    world = World(tmp_path / "world", 128, 64)
    world.head.noise = 0
    scene = np.full((64, 128, 3), 128, np.uint8)
    scene[:, 64:] = 200, 40, 40
    world.show(scene)
    assert chip.lib.fl_attach(chip.at, str(world.path).encode())
    setup(chip, 128, 64)
    chip[CTRL], chip[0x104] = 1, 1
    push(chip, 0, 64, 0)
    for _ in range(40):
        chip.lib.fl_advance(chip.at, 1_000_000)
    assert chip[DONE] == VALID and world.head.started == 2
    y, c = planes(chip, 0, 128, 64)
    assert c[10, 97] > 150 > c[10, 96] and y[10, 10] > 60
    # A cut cable, a dead sensor and a stuck bus can be asked for from outside.
    world.head.fault_ms[1] = 50
    for _ in range(20):
        chip.lib.fl_advance(chip.at, 1_000_000)
    assert 0 < world.head.fault_ms[1] <= 30
