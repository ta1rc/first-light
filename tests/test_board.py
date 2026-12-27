"""The emulated board: my Verilog, a real Linux kernel, my driver. Skipped if board/build.sh has not been run."""

import re
import subprocess
from itertools import pairwise

import pytest

from app import board
from app.chip import FAULTS, World
from tests.test_media import BUILD, CACHE, Laptop

pytestmark = pytest.mark.skipif(
    not (board.SHARE / "normal/Image").exists() or not (CACHE / "qemu-build/qemu-system-aarch64").exists(), reason="needs board/build.sh"
)


class Board(Laptop):
    """The same as the laptop, but the camera program runs on Linux on the board."""

    def __init__(self, folder, kernel="normal", port=18060):
        self.world, self.port, self.address = World(folder / "world"), port, "127.0.0.1"
        self.scene = subprocess.Popen(
            [BUILD / "scene", self.world.path, CACHE / "scene.loop"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
        )
        while self.scene.stdout.readline().strip() != "playing":
            pass
        board.install()
        self.log = open(folder / "camera.log", "w+")
        ports = (f"udp:127.0.0.1:{port}-:5060", f"udp:127.0.0.1:{port + 10}-:5004")
        self.camera = subprocess.Popen(
            board.command(self.world.path, "camera.sh", kernel, ports=ports), stdin=subprocess.PIPE, stdout=self.log, stderr=self.log
        )

    def tell(self, line):
        self.camera.stdin.write(line.encode() + b"\n")
        self.camera.stdin.flush()

    def fault(self, name, ms):
        self.world.head.fault_ms[FAULTS[name]] = ms


def test_the_official_checker_finds_nothing(tmp_path):
    said = board.run(World(tmp_path / "world").path, "compliance.sh", "debug", timeout=120)
    assert re.search(r"Succeeded: (\d+), Failed: 0, Warnings: 0", said), said[-1500:]


def test_rough_treatment_on_a_kernel_that_reports_every_mistake(tmp_path):
    said = board.run(World(tmp_path / "world").path, "hard.sh", "debug", timeout=240, until="--- end")
    complaints = said.partition("--- complaints from the kernel")[2].partition("--- end")[0].strip()
    assert "--- end" in said and not complaints, said[-3000:]


def test_one_call_survives_everything(tmp_path):
    with Board(tmp_path) as b:
        plan = {2: lambda: b.fault("sensor_cut", 400), 4: lambda: b.fault("stall_bus", 400), 6: lambda: b.fault("refuse_bus", 100), 8: lambda: b.fault("lose_irq", 400),
                10: lambda: b.tell("unplug"), 10.8: lambda: b.tell("plug"), 13: "weather 0.05 2 30 8 2000"}  # fmt: skip
        seen = b.view(18, plan)
    times = [p["complete"] for p in seen]
    gaps = [b - a for a, b in pairwise(times)]
    assert max(gaps) < 1.3 and times[-1] - times[0] > 16
    assert "Call trace" not in b.said() and "BUG" not in b.said()
