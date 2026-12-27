"""The encoder, the network and the calls, each judged by something I did not write where that is possible."""

import json
import shutil
import struct
import subprocess
import time
from itertools import pairwise
from pathlib import Path

import numpy as np
import pytest

from app.board import CACHE
from app.chip import ROOT, World

BUILD = ROOT / "build"
ffmpeg = pytest.mark.skipif(not shutil.which("ffmpeg"), reason="needs ffmpeg")


def noise_and_shapes(w: int, h: int, frames: int, seed: int) -> bytes:
    """Smooth hills that move, a sharp square that moves differently, a cut to another scene, and noise."""
    dice, out = np.random.default_rng(seed), []
    y, x = np.mgrid[0:h, 0:w]
    for t in range(frames):
        s = 40 if t >= frames // 2 else 0
        luma = 128 + 60 * np.sin((x + 2.3 * t + s) / 17) * np.cos((y - 1.1 * t) / (11 + s)) + dice.normal(0, 2, (h, w))
        luma[(t * 3) % h : (t * 3) % h + h // 4, (t * 5) % w : (t * 5) % w + w // 4] = 230 - s
        chroma = np.stack([128 + 50 * np.sin((x[::2, ::2] + t) / 23), 128 + 40 * np.cos((y[::2, ::2] - t) / 13)], -1)
        out += [np.clip(luma, 0, 255).astype(np.uint8).tobytes(), np.clip(chroma, 0, 255).astype(np.uint8).tobytes()]
    return b"".join(out)


def encode(folder: Path, program: str, w: int, h: int, qp: int, *extra) -> dict:
    args = [BUILD / program, w, h, qp, folder / "in", folder / "out.h264", folder / "believed", *extra]
    p = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    return json.loads(p.stdout)


def decode(folder: Path) -> bytes:
    p = subprocess.run(
        ["ffmpeg", "-v", "warning", "-i", folder / "out.h264", "-fps_mode", "passthrough", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"],
        capture_output=True,
    )
    assert p.returncode == 0
    return p.stdout


@ffmpeg
@pytest.mark.parametrize("size", [(16, 16), (176, 144), (640, 480), (1280, 720)])
@pytest.mark.parametrize("qp", [10, 18, 27, 36, 44, 51])
def test_another_decoder_sees_exactly_what_the_encoder_believes(tmp_path, size, qp):
    (tmp_path / "in").write_bytes(noise_and_shapes(*size, 8, qp))
    encode(tmp_path, "encode-checked", *size, qp)
    assert decode(tmp_path) == (tmp_path / "believed").read_bytes()


@ffmpeg
@pytest.mark.parametrize("seed", range(8))
def test_it_also_does_when_pictures_never_arrive(tmp_path, seed):
    (tmp_path / "in").write_bytes(noise_and_shapes(320, 240, 60, seed))
    r = encode(tmp_path, "encode-checked", 320, 240, 30, "lose", seed + 1)
    assert r["lost"] > 0
    assert decode(tmp_path) == (tmp_path / "believed").read_bytes()


def test_the_fast_code_gives_the_same_bytes_as_the_plain_code(tmp_path):
    (tmp_path / "in").write_bytes(noise_and_shapes(640, 480, 12, 5))
    encode(tmp_path, "encode", 640, 480, 26)
    fast = (tmp_path / "out.h264").read_bytes()
    encode(tmp_path, "encode-plain", 640, 480, 26)
    assert fast == (tmp_path / "out.h264").read_bytes()


def test_packets_calls_and_speed():
    p = subprocess.run([BUILD / "units-checked"], capture_output=True, text=True)
    assert (p.returncode, p.stdout, p.stderr) == (0, "", "")


def test_strangers_may_send_anything():
    p = subprocess.run([BUILD / "fuzz-checked", "5", str(int(time.time()) % 100000)], capture_output=True, text=True)
    assert p.returncode == 0, p.stderr[-3000:]


@pytest.mark.parametrize("how", ["reference", "key"])
def test_a_terrible_network_never_freezes_the_picture_for_long(tmp_path, how):
    (tmp_path / "in").write_bytes(noise_and_shapes(320, 240, 60, 1))
    args = [BUILD / "call", 320, 240, tmp_path / "in", 60, how, 0.10, 3, 40, 8, 1500, 3]
    r = json.loads(subprocess.run([str(a) for a in args], capture_output=True, check=True).stdout)
    assert r["shown"] > 1200 and r["longest_gap"] < 1500 and r["delay_median"] < 120


# ---- The real programs, talking to each other


class Laptop:
    def __init__(self, folder: Path, address: str = "127.0.0.1", port: int = 17060):
        self.world, self.port, self.address = World(folder / "world"), port, address
        self.scene = subprocess.Popen(
            [BUILD / "scene", self.world.path, CACHE / "scene.loop"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
        )
        while self.scene.stdout.readline().strip() != "playing":
            pass
        self.log = open(folder / "camera.log", "w+")
        args = ["--source", self.world.path, "--address", address, "--sip", port, "--media", port + 10]
        self.camera = subprocess.Popen([BUILD / "camera", *map(str, args)], stdin=subprocess.PIPE, stdout=self.log)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.camera.kill()
        self.scene.kill()

    def said(self) -> str:
        return Path(self.log.name).read_text()

    def view(self, seconds: float, at: dict | None = None) -> list[dict]:
        """Calls the camera, and returns the pictures. `at` maps seconds to things to do."""
        at, seen = dict(at or {}), []
        viewer = subprocess.Popen(
            [BUILD / "viewer", self.address, str(self.port), str(self.port + 10)], stdin=subprocess.PIPE, stdout=subprocess.PIPE
        )
        begin = time.time()
        while time.time() < begin + seconds:
            size = struct.unpack("<I", viewer.stdout.read(4))[0]
            head, _, body = viewer.stdout.read(size).partition(b"\0")
            m = json.loads(head)
            if m["kind"] == "picture":
                seen.append(m | {"data": body})
            for t in [t for t in at if time.time() > begin + t]:
                act = at.pop(t)
                if isinstance(act, str):
                    viewer.stdin.write(act.encode() + b"\n")
                    viewer.stdin.flush()
                else:
                    act()
        viewer.stdin.write(b"quit\n")
        viewer.stdin.close()
        viewer.wait(5)
        return seen


@ffmpeg
def test_a_whole_call_with_losses_decodes_without_a_single_complaint(tmp_path):
    with Laptop(tmp_path) as laptop:
        seen = laptop.view(8, {2: "weather 0.08 3 20 5 2000"})
        time.sleep(0.3)
    assert len(seen) > 120 and seen[0]["key"]
    (tmp_path / "out.h264").write_bytes(b"".join(p["data"] for p in seen))
    p = subprocess.run(
        ["ffmpeg", "-v", "error", "-err_detect", "explode", "-i", tmp_path / "out.h264", "-f", "null", "-"], capture_output=True, text=True
    )
    assert p.returncode == 0 and "error while decoding" not in p.stderr
    assert "hung up" in laptop.said()


@pytest.mark.parametrize(
    "fault,ms,most", [("sensor_cut", 500, 800), ("sensor_dead", 500, 800), ("stall_bus", 500, 800), ("refuse_bus", 100, 400), ("lose_irq", 500, 450)]
)
def test_the_call_survives_every_fault(tmp_path, fault, ms, most):
    from app.chip import FAULTS

    with Laptop(tmp_path) as laptop:
        seen = laptop.view(4, {2: lambda: laptop.world.head.fault_ms.__setitem__(FAULTS[fault], ms)})
    times = [p["complete"] for p in seen]
    gaps = [1000 * (b - a) for a, b in pairwise(times)]
    assert max(gaps) < most and times[-1] - times[0] > 3
    if fault != "lose_irq":
        assert max(gaps) > ms * 0.8  # it did happen


def test_the_colours_are_right_under_any_lamp(tmp_path):
    """The bottom row of the chart is grey. It has to stay grey when the lamp is yellow or blue."""
    if not shutil.which("ffmpeg"):
        pytest.skip("needs ffmpeg")
    for lamp in ((1, 1, 1), (1.4, 1, 0.55), (0.6, 1, 1.4)):
        with Laptop(tmp_path) as laptop:
            laptop.world.head.lamp[:] = lamp
            seen = laptop.view(4)
        (tmp_path / "out.h264").write_bytes(b"".join(p["data"] for p in seen))
        rgb = subprocess.run(
            ["ffmpeg", "-v", "error", "-sseof", "-0.2", "-i", tmp_path / "out.h264", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"], capture_output=True
        ).stdout
        if len(rgb) < 921600:
            rgb = subprocess.run(
                ["ffmpeg", "-v", "error", "-i", tmp_path / "out.h264", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"], capture_output=True
            ).stdout
        picture = np.frombuffer(rgb[-921600:], np.uint8).reshape(480, 640, 3)
        grey = picture[286:300, 105:115].mean((0, 1))
        assert np.ptp(grey) < 26, (lamp, grey)


PHONE = CACHE / "baresip"


@pytest.mark.skipif(not (PHONE / "avcodec.so").exists(), reason="needs tests/get-phone.sh")
def test_an_ordinary_phone_can_call_the_camera(tmp_path):
    address = subprocess.run("ipconfig getifaddr en0 || hostname -I | cut -d' ' -f1", shell=True, capture_output=True, text=True).stdout.split()
    if not address:
        pytest.skip("baresip wants a network address other than 127.0.0.1")
    modules = Path(subprocess.run(["brew", "--prefix", "baresip"], capture_output=True, text=True).stdout.strip()) / "lib/baresip/modules"
    config = tmp_path / "phone"
    config.mkdir()
    (config / "accounts").write_text(f"<sip:phone@{address[0]}>;regint=0;video_codecs=H264\n")
    (config / "contacts").write_text("")
    wanted = [modules / f"{m}.so" for m in ("menu", "stdio", "g711", "ausine", "aubridge", "fakevideo")] + [
        PHONE / "avcodec.so",
        PHONE / "snapshot.so",
    ]
    (config / "config").write_text(
        f"sip_listen {address[0]}:17090\nmodule_path /\naudio_source ausine,440\naudio_player aubridge,none\naudio_alert aubridge,none\n"
        "video_source fakevideo,nil\nvideo_display fakevideo,nil\nvideo_size 640x480\n"
        + "".join(f"module {m}\n" for m in wanted)
        + f"module_app {modules / 'account.so'}\n"
    )
    with Laptop(tmp_path, address[0]) as laptop:
        p = subprocess.Popen(
            ["baresip", "-f", config, "-e", f"/dial sip:camera@{address[0]}:{laptop.port}", "-t", "7"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            cwd=config,
        )
        time.sleep(4)
        p.stdin.write(b"/snapshot_recv shot\n")
        p.stdin.flush()
        said = p.communicate(timeout=20)[0].decode(errors="replace")
        time.sleep(0.3)
        log = laptop.said()
    assert "640 x 480" in said, said[-2000:]
    assert (config / "shot").stat().st_size > 100_000  # a PNG of a real picture, not a grey rectangle
    assert '"event":"call"' in log and '"event":"hung up"' in log
