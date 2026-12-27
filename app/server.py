"""Runs the whole thing: the scene, the camera (on this laptop or on the emulated board), the viewer, and the page.

python -m app.server [laptop | board] [--port 8420]
"""

import argparse
import asyncio
import json
import signal
import socket
import struct
import subprocess
import sys
import time

import numpy as np

from app import board
from app.chip import FAULTS, LOG, ROOT, World
from app.web import Client, Server

CLOCK = getattr(time, "CLOCK_MONOTONIC_RAW", time.CLOCK_MONOTONIC) if sys.platform == "darwin" else time.CLOCK_MONOTONIC
CLEAR = {"loss": 0.0, "burst": 1.0, "delay": 0.0, "jitter": 0.0, "kbps": 0.0}
STORIES = {  # what happened, and how it was survived
    "sensor_cut": "The cable to the sensor was cut for {ms} ms. {unusable} half pictures were marked as damaged and none of them was sent.",
    "sensor_dead": "The sensor went silent for {ms} ms. The driver kept its buffers and waited.",
    "stall_bus": "Memory stopped answering for {ms} ms. The chip threw away what it could not write and said so.",
    "refuse_bus": "Memory refused every write for {ms} ms. {unusable} damaged pictures were kept away from the encoder.",
    "lose_irq": "Interrupts got lost for {ms} ms. The driver's watchdog found the finished pictures by itself.",
    "unplug": "The camera was pulled out for {ms} ms. The program noticed, waited, and opened it again. The call never ended.",
    "power": "The power was pulled. The first picture was back {back} s after the power was.",
}


def now() -> float:
    return time.clock_gettime(CLOCK)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Studio:
    def __init__(self, mode: str, port: int):
        self.mode = mode
        board.CACHE.mkdir(parents=True, exist_ok=True)
        self.port = port
        self.world = World(board.CACHE / f"live-{port}.world")  # one each, so that two can run at once
        self.server = Server(ROOT / "app", self.joined, self.heard, self.webcam)
        self.programs: dict[str, asyncio.subprocess.Process] = {}
        self.tasks: set[asyncio.Task] = set()
        self.camera: dict = {}
        self.network: dict = {}
        self.console: list[str] = []
        self.weather = dict(CLEAR)
        self.recover = "reference"
        self.source, self.webcam_at = "table", 0.0
        self.painting: str | None = "0"
        self.powered = self.first_picture = 0.0
        self.starting = False
        self.last_picture = 0.0
        self.incident: dict | None = None
        self.log: list[dict] = []
        self.closing = False

    # ---- Programs

    async def spawn(self, name: str, args: list[str], reader) -> None:
        p = await asyncio.create_subprocess_exec(
            *args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT if name == "camera" else None, limit=1 << 22
        )
        self.programs[name] = p
        task = asyncio.create_task(reader(p))
        self.tasks.add(task)
        task.add_done_callback(self.tasks.discard)

    def say(self, name: str, line: str) -> None:
        p = self.programs.get(name)
        if p and p.returncode is None and p.stdin and not p.stdin.is_closing():
            p.stdin.write((line + "\n").encode())

    async def stop(self, name: str) -> None:
        p = self.programs.pop(name, None)
        if p and p.returncode is None:
            p.kill()
            await p.wait()

    async def run(self) -> None:
        await self.server.start(self.port)
        print(f"First Light is at http://localhost:{self.port}", flush=True)
        await self.spawn("scene", [str(ROOT / "build/scene"), str(self.world.path), str(board.CACHE / "scene.loop")], self.read_scene)
        while self.painting is not None:
            await asyncio.sleep(0.05)
        await self.power_on()
        while not self.closing:
            await asyncio.sleep(0.25)
            self.look_after()

    async def power_on(self) -> None:
        sip, media = free_port(), free_port()
        while media % 2 or abs(media - sip) < 2:
            media = free_port()
        self.powered, self.starting = now(), True
        if self.mode == "board":
            board.install()
            args = board.command(self.world.path, "camera.sh", ports=(f"udp:127.0.0.1:{sip}-:5060", f"udp:127.0.0.1:{media}-:5004"))
        else:
            args = [str(ROOT / "build/camera"), "--source", str(self.world.path), "--sip", str(sip), "--media", str(media)]
        await self.spawn("camera", args, self.read_camera)
        await self.spawn("viewer", [str(ROOT / "build/viewer"), "127.0.0.1", str(sip), str(media)], self.read_viewer)
        self.say("camera", f"recover {self.recover}")
        self.say("viewer", f"recover {self.recover}")
        self.set_weather()

    async def pull_the_power(self) -> None:
        self.happened("power")
        await self.stop("viewer")
        await self.stop("camera")
        await asyncio.sleep(0.6)
        await self.power_on()

    async def close(self) -> None:
        self.closing = True
        for name in ("viewer", "camera", "scene"):
            await self.stop(name)
        self.world.path.unlink(missing_ok=True)

    # ---- What the programs say

    async def read_scene(self, p) -> None:
        async for line in p.stdout:
            words = line.decode().split()
            self.painting = None if words[0] == "playing" else words[1]
            self.server.tell(self.state())

    async def read_camera(self, p) -> None:
        async for raw in p.stdout:
            line = raw.decode(errors="replace").rstrip()
            if line.startswith('{"pictures"'):
                self.camera = json.loads(line)
            elif line:
                self.console = [*self.console[-199:], line]
                self.server.tell({"kind": "console", "line": line})

    async def read_viewer(self, p) -> None:
        try:
            while True:
                size = struct.unpack("<I", await p.stdout.readexactly(4))[0]
                head, _, picture = (await p.stdout.readexactly(size)).partition(b"\0")
                m = json.loads(head)
                if m["kind"] == "network":
                    self.network = m
                    self.server.tell(self.state())
                elif m["kind"] == "picture":
                    self.picture(m, picture)
        except asyncio.IncompleteReadError:
            pass

    def picture(self, m: dict, data: bytes) -> None:
        shot = self.find_shot(m["frame"])
        if shot:
            start = shot[0]
            readout = 1000 * (shot[1] - start) if shot[1] else m["wait"]
            m["start"] = start
            m["sensor"], m["driver"] = readout, max(m["wait"] - readout, 0)
            m["network"] = max(1000 * (m["complete"] - start) - m["wait"] - m["encode"], 0)
        if self.starting:
            self.starting, self.first_picture = False, m["complete"] - self.powered
        if self.incident:
            self.incident["gap"] = max(self.incident["gap"], 1000 * (m["complete"] - max(self.last_picture, self.incident["at"])))
            self.incident["pictures"].append(m["complete"])
        self.last_picture = m["complete"]
        self.server.tell(json.dumps(m).encode() + b"\0" + data)

    def find_shot(self, frame: int) -> tuple[float, float] | None:
        """When did the light of this picture fall? The sensor keeps a list, on the clock of this computer."""
        head = self.world.head
        for back in range(1, min(head.started, LOG) + 1):
            s = head.log[(head.started - back) % LOG]
            if s.frame == frame:
                return s.start_ns / 1e9, s.end_ns / 1e9
        return None

    # ---- Things going wrong

    def happened(self, what: str, ms: int = 0) -> None:
        self.finish_incident()
        self.incident = {"what": what, "ms": ms, "at": now(), "gap": 0.0, "pictures": [], "before": self.camera.get("unusable", 0)}

    def finish_incident(self) -> None:
        i, self.incident = self.incident, None
        if not i or not i["pictures"]:
            return
        back = self.first_picture if i["what"] == "power" else 0
        text = STORIES[i["what"]].format(ms=i["ms"], unusable=max(self.camera.get("unusable", 0) - i["before"], 0), back=f"{back:.1f}")
        self.report(f"{text} The picture stood still for {i['gap']:.0f} ms.")

    def report(self, text: str) -> None:
        entry = {"kind": "event", "at": time.strftime("%H:%M:%S"), "text": text}
        self.log = [*self.log[-49:], entry]
        self.server.tell(entry)

    def look_after(self) -> None:
        """Ends an incident once pictures flow again, and pulls the scene back if the webcam has stopped."""
        i, t = self.incident, now()
        if i and t > i["at"] + i["ms"] / 1000 + 1 and len([p for p in i["pictures"] if p > t - 0.6]) > 10:
            self.finish_incident()
        if self.source == "webcam" and t > self.webcam_at + 2:
            self.look_at("table")
        if self.world.head.raw_ready:
            raw = self.world.raw()
            self.world.head.raw_ready = 0
            self.server.tell(b'{"kind":"raw"}\0' + raw.tobytes())
        viewer, camera = self.programs.get("viewer"), self.programs.get("camera")
        if camera and camera.returncode is not None:
            self.programs.pop("camera")
            self.report("The camera program stopped by itself. The console says why.")
        if viewer and viewer.returncode is not None:
            self.programs.pop("viewer")

    def webcam(self, rgba: bytes) -> None:
        if len(rgba) != self.world.width * self.world.height * 4:
            return
        self.webcam_at = now()
        self.look_at("webcam")
        self.world.show(np.frombuffer(rgba, np.uint8).reshape(-1, 4)[:, :3])

    def look_at(self, what: str) -> None:
        if what != self.source:
            self.source = what
            self.say("scene", "pause" if what == "webcam" else "play")

    def set_weather(self) -> None:
        w = self.weather
        self.say("viewer", f"weather {w['loss']} {w['burst']} {w['delay']} {w['jitter']} {w['kbps']}")

    # ---- The page

    def state(self) -> dict:
        head = self.world.head
        return {"kind": "state", "mode": self.mode, "painting": self.painting, "camera": self.camera, "network": self.network, "weather": self.weather,
                "recover": self.recover, "source": self.source, "first_picture": round(self.first_picture, 2), "lamp": list(head.lamp),
                "waiting": self.starting}  # fmt: skip

    def joined(self, c: Client) -> None:
        c.send(self.state())
        for line in self.console:
            c.send({"kind": "console", "line": line})
        for entry in self.log:
            c.send(entry)
        self.say("viewer", "key")  # a new screen has nothing to build on

    async def heard(self, c: Client, m: dict) -> None:
        match m:
            case {"ping": float() | int() as t}:
                c.send({"kind": "pong", "ping": t, "now": now()})
            case {"fault": str() as name} if name in FAULTS:
                ms = 150 if name == "refuse_bus" else 600
                self.happened(name, ms)
                self.world.head.fault_ms[FAULTS[name]] = ms
            case {"do": "unplug"} if self.mode == "board":
                self.happened("unplug", 1000)
                self.say("camera", "unplug")
                await asyncio.sleep(1)
                self.say("camera", "plug")
            case {"do": "power"} if not self.starting:
                await self.pull_the_power()
            case {"do": "key"}:
                self.say("viewer", "key")
            case {"do": "raw"}:
                self.world.head.raw_wanted = 1
            case {"stress": bool() as on} if self.mode == "board":
                self.say("camera", f"stress {'on' if on else 'off'}")
            case {"recover": "key" | "reference" as how}:
                self.recover = how
                self.say("camera", f"recover {how}")
                self.say("viewer", f"recover {how}")
            case {"lamp": [*rgb]} if len(rgb) == 3:
                self.world.head.lamp[:] = [min(max(float(v), 0.0), 4.0) for v in rgb]
            case {"weather": dict() as w}:
                limits = {"loss": 0.5, "burst": 20, "delay": 500, "jitter": 100, "kbps": 20000}
                self.weather = {k: min(max(float(w.get(k, 0)), 0), top) for k, top in limits.items()}
                self.set_weather()
                self.server.tell(self.state())


async def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("mode", nargs="?", choices=("laptop", "board"), default="laptop")
    p.add_argument("--port", type=int, default=8420)
    a = p.parse_args()
    studio = Studio(a.mode, a.port)
    loop, task = asyncio.get_running_loop(), asyncio.current_task()
    for s in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(s, task.cancel)
    try:
        await studio.run()
    except asyncio.CancelledError:
        pass
    finally:
        await studio.close()


if __name__ == "__main__":
    asyncio.run(main())
