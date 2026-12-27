"""Measures what the README claims, and writes docs/measured.json: python -m tests.measure [delay | faults | power | networks | encoder ...]"""

import json
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import time
from itertools import pairwise
from pathlib import Path

from app.board import CACHE
from app.chip import LOG, ROOT
from tests.networks import NETWORKS, compare
from tests.record import record
from tests.test_board import Board
from tests.test_media import BUILD, Laptop

OUT = ROOT / "docs/measured.json"


def spread(values: list[float]) -> dict:
    s = sorted(values)
    return {
        "median": round(s[len(s) // 2], 1),
        "p95": round(s[int(len(s) * 0.95)], 1),
        "p99": round(s[int(len(s) * 0.99)], 1),
        "worst": round(s[-1], 1),
        "count": len(s),
    }


def timed_call(b: Laptop, seconds: float, at: dict | None = None) -> list[dict]:
    """A call in which every picture is matched with the moment its light fell."""
    shots: dict[int, tuple[float, float]] = {}

    def look():
        for s in b.world.head.log[:LOG]:
            if s.end_ns:
                shots[s.frame, s.start_ns] = (s.start_ns / 1e9, s.end_ns / 1e9)

    plan = {t: look for t in range(1, int(seconds))} | (at or {})
    seen = b.view(seconds, plan)
    look()
    for p in seen:
        near = [v for (f, _), v in shots.items() if f == p["frame"] and 0 < p["complete"] - v[0] < 3]
        if near:
            start, end = max(near)
            p["sensor"] = 1000 * (end - start)
            p["linux"] = max(p["wait"] - p["sensor"], 0)
            p["total"] = 1000 * (p["complete"] - start)
            p["network"] = p["total"] - p["wait"] - p["encode"]
    return [p for p in seen if "total" in p]


def delay(folder: Path) -> dict:
    parts = ("total", "sensor", "wait", "linux", "encode", "network")
    taken: dict[str, list[dict]] = {}
    for _ in range(4):  # taking turns, so that whatever else this computer does hits all of them alike
        for name, kernel, busy in (
            ("board", "normal", False),
            ("board, busy", "normal", True),
            ("real-time", "rt", False),
            ("real-time, busy", "rt", True),
        ):
            with Board(folder, kernel) as b:
                seen = timed_call(b, 25, {2.5: lambda b=b: b.tell("stress on")} if busy else None)
            kept = [p for p in seen if p["complete"] > seen[0]["complete"] + 4]
            taken.setdefault(name, []).extend(kept)
            print(name, spread([p["total"] for p in kept]), flush=True)
    with Laptop(folder) as b:
        taken["laptop"] = timed_call(b, 25)[90:]
    return {name: {k: spread([p[k] for p in seen]) | {"over 60 ms": sum(p[k] > 60 for p in seen)} for k in parts} for name, seen in taken.items()}


def faults(folder: Path) -> dict:
    out: dict[str, list[float]] = {}
    kinds = {"sensor_cut": 600, "sensor_dead": 600, "stall_bus": 600, "refuse_bus": 150, "lose_irq": 600, "unplug": 1000}
    for _ in range(5):
        with Board(folder) as b:
            plan, begins = {}, {}

            def do(kind, ms, b=b, begins=begins):
                begins[kind] = time.clock_gettime(time.CLOCK_MONOTONIC_RAW) if sys.platform == "darwin" else time.monotonic()
                if kind == "unplug":
                    b.tell("unplug")
                    time.sleep(ms / 1000)
                    b.tell("plug")
                else:
                    b.fault(kind, ms)

            for i, (kind, ms) in enumerate(kinds.items()):
                plan[3 + 3 * i] = lambda kind=kind, ms=ms: do(kind, ms)
            times = [p["complete"] for p in b.view(3 + 3 * len(kinds), plan)]
        for kind, ms in kinds.items():
            # How long after the fault was over did the picture move again?
            over = begins[kind] + ms / 1000
            gap = max((y - x, y) for x, y in pairwise(times) if begins[kind] - 0.05 < y < over + 1.5)
            out.setdefault(kind, []).append(round(1000 * (gap[1] - over)) if kind != "lose_irq" else round(1000 * gap[0]))
    print(out)
    return {k: {"median": statistics.median(v), "worst": max(v), "all": v} for k, v in out.items()}


def power(folder: Path) -> dict:
    def first(make) -> float:
        with make() as b:
            begin = time.clock_gettime(time.CLOCK_MONOTONIC_RAW) if sys.platform == "darwin" else time.monotonic()
            return b.view(4)[0]["complete"] - begin

    out = [round(first(lambda: Board(folder)), 2) for _ in range(10)]
    print(out)
    return {"median": statistics.median(out), "worst": max(out), "all": out}


def networks(folder: Path) -> dict:
    record(150, folder / "clip")
    out: dict[str, dict] = {}
    for (name, how), r in compare(str(folder / "clip"), 12).items():
        out.setdefault(name, {"network": NETWORKS[name]})[how] = {k: round(v, 1) for k, v in r.items()}
        print(name, how, out[name][how], flush=True)
    return out


def encoder(folder: Path) -> dict:
    """The same clip through this encoder and through x264, which many people have improved for twenty years."""
    clip = folder / "clip"
    record(150, clip)

    def quality(decoded: Path, pixels: str) -> float:
        raw = ["-f", "rawvideo", "-s", "640x480", "-pix_fmt"]
        args = ["ffmpeg", "-hide_banner", *raw, pixels, "-i", decoded, *raw, "nv12", "-i", clip, "-lavfi", "psnr", "-f", "null", "-"]
        return float(re.search(r"PSNR y:([\d.]+)", subprocess.run(args, capture_output=True, text=True).stderr)[1])

    out: dict = {"first light": [], "x264 as fast as it goes": [], "x264 with care": []}
    for qp in (20, 24, 28, 32, 36, 40):
        r = json.loads(
            subprocess.run([str(a) for a in (BUILD / "encode", 640, 480, qp, clip, folder / "o", folder / "b")], capture_output=True).stdout
        )
        out["first light"].append({"qp": qp, "kbps": round(r["bytes"] * 8 / 5000), "psnr": quality(folder / "b", "yuv420p"), "ms": r["ms"]})
        for name, preset in (("x264 as fast as it goes", "ultrafast"), ("x264 with care", "medium")):
            args = [
                "ffmpeg",
                "-y",
                "-v",
                "error",
                "-f",
                "rawvideo",
                "-pix_fmt",
                "nv12",
                "-s",
                "640x480",
                "-r",
                "30",
                "-i",
                clip,
                "-c:v",
                "libx264",
                "-preset",
                preset,
            ]
            args += ["-profile:v", "baseline", "-tune", "zerolatency", "-threads", "1", "-qp", str(qp), "-f", "h264", folder / "x"]
            begin = time.time()
            subprocess.run(args, check=True)
            took = 1000 * (time.time() - begin) / 150
            subprocess.run(["ffmpeg", "-y", "-v", "error", "-i", folder / "x", "-pix_fmt", "yuv420p", "-f", "rawvideo", folder / "xd"], check=True)
            out[name].append(
                {"qp": qp, "kbps": round((folder / "x").stat().st_size * 8 / 5000), "psnr": quality(folder / "xd", "yuv420p"), "ms": round(took, 2)}
            )
    # Bits needed for the same quality, on average over the range both reach.
    import numpy as np

    def rate(points, at):
        p = sorted((x["psnr"], np.log(x["kbps"])) for x in points)
        return np.interp(at, [a for a, _ in p], [b for _, b in p])

    mine = out["first light"]
    for name in ("x264 as fast as it goes", "x264 with care"):
        low = max(min(x["psnr"] for x in s) for s in (mine, out[name]))
        high = min(max(x["psnr"] for x in s) for s in (mine, out[name]))
        at = np.linspace(low, high, 100)
        out[f"bits compared with {name}"] = round(float(100 * (np.exp(np.mean(rate(mine, at) - rate(out[name], at))) - 1)), 1)
    print(json.dumps(out, indent=1))
    return out


if __name__ == "__main__":
    todo = {f.__name__: f for f in (delay, faults, power, networks, encoder)}
    OUT.parent.mkdir(exist_ok=True)
    CACHE.mkdir(parents=True, exist_ok=True)
    for name in sys.argv[1:] or todo:
        with tempfile.TemporaryDirectory() as folder:
            result = todo[name](Path(folder))
        known = json.loads(OUT.read_text()) if OUT.exists() else {}
        known |= {
            "machine": f"{platform.machine()}, macOS {platform.mac_ver()[0]}" if sys.platform == "darwin" else platform.platform(),
            name: result,
        }
        OUT.write_text(json.dumps(known, indent=1) + "\n")
