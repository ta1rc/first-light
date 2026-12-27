"""Starts the emulated board."""

import os
import shutil
import subprocess
import time
from pathlib import Path

from app.chip import ROOT

CACHE = Path(os.environ.get("CACHE", Path.home() / "Library/Caches/first-light"))
SHARE = CACHE / "share"


def command(world: Path, run: str = "", kernel: str = "normal", cores: int = 2, memory: int = 768, monitor: str = "", ports=()) -> list[str]:
    net = "user,id=net" + "".join(f",hostfwd={p}" for p in ports)
    args = [
        str(CACHE / "qemu-build/qemu-system-aarch64"), "-M", "virt,gic-version=3,acpi=off", "-accel", "hvf", "-cpu", "host",
        "-smp", str(cores), "-m", str(memory), "-nodefaults", "-display", "none", "-serial", "stdio",
        "-kernel", str(SHARE / kernel / "Image"),
        "-append", f"root=/dev/vda ro quiet loglevel=5 console=ttyAMA0 init=/sbin/fl-init fl.kernel={kernel} fl.run={run}",
        "-drive", f"file={CACHE / 'rootfs.ext4'},format=raw,if=none,id=disk,snapshot=on", "-device", "virtio-blk-device,drive=disk",
        "-netdev", net, "-device", "virtio-net-device,netdev=net",
        "-fsdev", f"local,id=share,path={SHARE},security_model=none", "-device", "virtio-9p-device,fsdev=share,mount_tag=share",
        "-device", f"firstlight,world={world}",
    ]  # fmt: skip
    return args + (["-monitor", f"unix:{monitor},server,nowait"] if monitor else [])


def install() -> None:
    """Puts the programs and scripts where the board can see them."""
    for script in (ROOT / "board" / "scripts").glob("*.sh"):
        shutil.copy(script, SHARE / script.name)


def run(world: Path, script: str, kernel: str = "normal", timeout: float = 300, until: str = "", **kw) -> str:
    """Boots, runs one script, powers off. Returns everything the board said, even if it had to be stopped.

    If `until` appears in what the board says, that is enough, and the board is switched off from outside."""
    install()
    log = CACHE / "board.log"
    with open(log, "w") as out:
        p = subprocess.Popen(command(world, script, kernel, **kw), stdin=subprocess.DEVNULL, stdout=out, stderr=out)
        end = time.monotonic() + timeout
        while p.poll() is None and time.monotonic() < end and not (until and until in log.read_text(errors="replace")):
            time.sleep(0.2)
        if p.poll() is None:
            p.kill()
            p.wait()
            if time.monotonic() >= end:
                out.write(f"\nSTOPPED after {timeout:.0f} s\n")
    return log.read_text(errors="replace")
