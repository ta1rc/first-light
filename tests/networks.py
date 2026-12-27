"""Bad networks, on an imaginary clock: python -m tests.networks CLIP.nv12 [CALLS]

Every call is 40 seconds and runs twice with the same luck: once repairing from the last good picture, once by starting again.
"""

import json
import statistics
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

from app.chip import ROOT

# loss, burst, delay, jitter, kbit/s, kbit/s after half the time
NETWORKS = {
    "Cable": (0, 1, 1, 0, 0, 0),
    "Busy café": (0.05, 2, 30, 8, 2500, 2500),
    "Far away": (0.03, 1, 100, 5, 2000, 2000),
    "In a lift": (0.15, 4, 50, 10, 800, 800),
    "Link drops to a sixth": (0, 1, 30, 3, 3000, 500),
}
SHOWN = ("kbps", "delay_median", "delay_95", "longest_gap", "frozen_ms_per_min", "psnr", "keys", "repairs", "breaks")


def call(clip: str, how: str, network: tuple, seed: int) -> dict:
    *first, after = network
    args = [ROOT / "build/call", 640, 480, clip, 40, how, *first, seed, after]
    return json.loads(subprocess.run([str(a) for a in args], capture_output=True, check=True).stdout)


def compare(clip: str, calls: int = 4) -> dict:
    out = {}
    with ThreadPoolExecutor(3) as pool:
        for name, network in NETWORKS.items():
            for how in ("reference", "key"):
                results = list(pool.map(lambda seed, how=how, network=network: call(clip, how, network, seed), range(1, calls + 1)))
                out[name, how] = {k: statistics.mean(r[k] for r in results) for k in SHOWN}
    return out


if __name__ == "__main__":
    print(f"{'':30}" + "".join(f"{k[:12]:>13}" for k in SHOWN))
    for (name, how), r in compare(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 4).items():
        print(f"{name + ', ' + how:30}" + "".join(f"{r[k]:13.1f}" for k in SHOWN))
