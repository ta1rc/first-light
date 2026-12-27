"""Records what the chip makes of the scene, noise and all, for tests and experiments: python -m tests.record SECONDS OUT.nv12"""

import subprocess
import sys
import tempfile
import time
from pathlib import Path

from app.board import CACHE
from app.chip import ROOT, Chip, World

W, H = 640, 480
MATRIX = (342, -85, -1, -63, 376, -57, 7, -127, 376)


def record(frames: int, out: Path) -> None:
    CACHE.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as folder, open(out, "wb") as f:
        world = World(Path(folder) / "world")
        scene = subprocess.Popen([ROOT / "build/scene", world.path, CACHE / "scene.loop"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        while scene.stdout.readline().strip() != "playing":
            pass
        chip = Chip()
        size = W * H * 3 // 2
        assert chip.lib.fl_attach(chip.at, str(world.path).encode())
        chip[0x18], chip[0x1C] = H << 16 | W, W
        for i, v in enumerate(MATRIX):
            chip[0x58 + 4 * i] = v & 0xFFF
        chip[0x4C], chip[0x54], chip[0x108] = 373, 482, 14100  # what the camera's own eye settles on

        def give(b: int) -> None:
            chip[0x20], chip[0x28], chip[0x30] = chip.BASE + b * size, chip.BASE + b * size + W * H, b

        for b in range(4):
            give(b)
        chip[0x08], chip[0x104] = 1, 1
        got = -5  # the first few are thrown away
        last = time.monotonic_ns()
        while got < frames:
            time.sleep(0.001)
            t = time.monotonic_ns()
            chip.lib.fl_advance(chip.at, t - last)
            last = t
            while (done := chip[0x34]) >> 31:
                chip[0x3C] = 1
                b = done & 255
                if 0 <= got < frames:
                    f.write(chip.memory[b * size : (b + 1) * size].tobytes())
                got += 1
                give(b)
        scene.kill()
        chip.close()


if __name__ == "__main__":
    record(round(float(sys.argv[1]) * 30), Path(sys.argv[2]))
