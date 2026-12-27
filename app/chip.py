"""The chip library and the scene file, from Python."""

import ctypes as C
import mmap
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
FAULTS = {"lose_irq": 0, "stall_bus": 1, "refuse_bus": 2, "sensor_cut": 3, "sensor_dead": 4}
SLOTS, PIXELS, LOG = 3, 8192, 64


class Shot(C.Structure):
    _fields_ = [("frame", C.c_uint32), ("scene", C.c_uint32), ("start_ns", C.c_uint64), ("end_ns", C.c_uint64)]


class WorldHeader(C.Structure):
    _fields_ = [
        ("magic", C.c_uint32), ("width", C.c_uint32), ("height", C.c_uint32), ("latest", C.c_uint32),
        ("scene", C.c_uint32 * SLOTS), ("lamp", C.c_float * 3), ("noise", C.c_float), ("fault_ms", C.c_int32 * len(FAULTS)),
        ("started", C.c_uint32), ("pad", C.c_uint32), ("log", Shot * LOG),
        ("raw_wanted", C.c_uint8), ("raw_ready", C.c_uint8), ("pad2", C.c_uint8 * 6),
    ]  # fmt: skip


class World:
    """What the camera looks at. Both sides map the same file."""

    def __init__(self, path: Path, width: int = 640, height: int = 480):
        size = PIXELS + width * height * (3 * SLOTS + 1)
        with open(path, "wb") as f:
            f.truncate(size)
        with open(path, "r+b") as f:
            self.map = mmap.mmap(f.fileno(), size)
        self.path, self.width, self.height = path, width, height
        self.head = WorldHeader.from_buffer(self.map)
        self.pixels = np.frombuffer(self.map, np.uint8, offset=PIXELS)
        self.head.width, self.head.height = width, height
        self.head.lamp[:] = 1, 1, 1
        self.head.noise = 1
        self.count = 0
        self.head.magic = 0x4C574F52

    def show(self, rgb) -> int:
        """Puts up a new picture. The slot being read is never the one being written."""
        slot = (self.head.latest + 1) % SLOTS
        size = self.width * self.height * 3
        self.pixels[slot * size : (slot + 1) * size] = np.frombuffer(rgb, np.uint8) if isinstance(rgb, bytes) else rgb.reshape(-1)
        self.count += 1
        self.head.scene[slot] = self.count
        self.head.latest = slot
        return self.count

    def raw(self) -> np.ndarray:
        start = self.width * self.height * 3 * SLOTS
        return self.pixels[start : start + self.width * self.height].reshape(self.height, self.width).copy()


WRITE = C.CFUNCTYPE(C.c_bool, C.c_void_p, C.c_uint64, C.POINTER(C.c_uint8), C.c_uint32)


def library() -> C.CDLL:
    lib = C.CDLL(str(ROOT / "build" / "libcamchip.dylib"))
    lib.fl_new.restype = C.c_void_p
    lib.fl_new.argtypes = [WRITE, C.c_void_p]
    lib.fl_free.argtypes = [C.c_void_p]
    lib.fl_read.argtypes, lib.fl_read.restype = [C.c_void_p, C.c_uint32], C.c_uint32
    lib.fl_store.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32]
    lib.fl_irq.argtypes, lib.fl_irq.restype = [C.c_void_p], C.c_bool
    lib.fl_pins.argtypes = [C.c_void_p, C.c_void_p, C.c_uint32]
    lib.fl_memory.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32, C.c_int32]
    lib.fl_attach.argtypes, lib.fl_attach.restype = [C.c_void_p, C.c_char_p], C.c_bool
    lib.fl_advance.argtypes = [C.c_void_p, C.c_uint64]
    return lib


class Chip:
    """The chip with a memory of its own to write into. Anything outside the memory is refused, as real buses do."""

    BASE = 0x4000_0000

    def __init__(self, memory: int = 4 << 20):
        self.lib = library()
        self.memory = np.zeros(memory, np.uint8)
        self.writes: list[tuple[int, int]] = []
        self._write = WRITE(self._on_write)
        self.at = self.lib.fl_new(self._write, None)

    def _on_write(self, _, addr, data, size):
        start = addr - self.BASE
        if start < 0 or start + size > len(self.memory):
            return False
        C.memmove(self.memory.ctypes.data + start, data, size)
        self.writes.append((start, size))
        return True

    def __getitem__(self, addr: int) -> int:
        return self.lib.fl_read(self.at, addr)

    def __setitem__(self, addr: int, value: int) -> None:
        self.lib.fl_store(self.at, addr, value & 0xFFFF_FFFF)

    @property
    def irq(self) -> bool:
        return self.lib.fl_irq(self.at)

    def pins(self, signal: np.ndarray) -> None:
        signal = np.ascontiguousarray(signal, np.uint16)
        self.lib.fl_pins(self.at, signal.ctypes.data, len(signal))

    def slow_memory(self, ready: int = 256, delay: int = 0, refuse: int = -1) -> None:
        self.lib.fl_memory(self.at, ready, delay, refuse)

    def close(self) -> None:
        if self.at:
            self.lib.fl_free(self.at)
        self.at = None
