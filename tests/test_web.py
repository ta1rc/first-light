"""The page's server: who may talk to it, and whether the whole product runs from one command."""

import base64
import json
import os
import signal
import socket
import subprocess
import sys
import time

import pytest

from app.chip import ROOT


class Page:
    """A browser reduced to one WebSocket."""

    def __init__(self, port: int):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(f"GET /live HTTP/1.1\r\nHost: localhost:{port}\r\nUpgrade: websocket\r\nSec-WebSocket-Key: {key}\r\n\r\n".encode())
        self.f = self.s.makefile("rb")
        assert b"101" in self.f.readline()
        while self.f.readline() != b"\r\n":
            pass

    def read(self) -> dict:
        size = self.f.read(2)[1]
        if size >= 126:
            size = int.from_bytes(self.f.read(2 if size == 126 else 8))
        head, _, body = self.f.read(size).partition(b"\0")
        return json.loads(head) | {"data": body}

    def say(self, m: dict) -> None:
        body = json.dumps(m).encode()
        assert len(body) < 126
        self.s.sendall(bytes([0x81, 0x80 | len(body), 0, 0, 0, 0]) + body)

    def until(self, wanted, seconds: float = 8) -> dict:
        end = time.time() + seconds
        while time.time() < end:
            if wanted(m := self.read()):
                return m
        raise AssertionError("it never came")


@pytest.fixture(scope="module")
def port(tmp_path_factory):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    with open(tmp_path_factory.mktemp("web") / "log", "w") as log:
        p = subprocess.Popen([sys.executable, "-m", "app.server", "laptop", "--port", str(port)], cwd=ROOT, stdout=log, stderr=log)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", port), 1).close()
                break
            except OSError:
                time.sleep(0.1)
        yield port
        p.send_signal(signal.SIGTERM)
        assert p.wait(5) == 0


def ask(port: int, path: str = "/", method: str = "GET", **fields) -> str:
    fields = {"Host": f"localhost:{port}", "Connection": "close"} | {k.replace("_", "-"): v for k, v in fields.items()}
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall((f"{method} {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in fields.items()) + "\r\n").encode())
        return s.recv(100).decode(errors="replace").split("\r\n")[0]


def test_only_our_own_page_may_use_the_camera(port):
    assert "200" in ask(port) and "200" in ask(port, "/page.js")
    assert "403" in ask(port, Origin="https://example.com")
    assert "403" in ask(port, Host="example.com:80")  # another site's name pointed at this computer
    assert "403" in ask(port, "/live", Origin="https://example.com", Upgrade="websocket", Sec_WebSocket_Key="x")
    assert "403" in ask(port, "/webcam", "POST", Origin="null", Content_Length="0")


@pytest.mark.parametrize("path", ["/server.py", "/../run.sh", "/%2e%2e/run.sh", "/..%2frun.sh", "//etc/passwd", "/nothing.html", "/."])
def test_only_the_page_is_served(port, path):
    assert "404" in ask(port, path)


def test_nonsense_does_not_stop_it(port):
    for m in ({"fault": "nothing"}, {"lamp": ["x", 1, 2]}, {"lamp": 5}, {"weather": {"loss": "much"}}, {"do": "unplug"}, [], {"do": ["power"]}):
        page = Page(port)
        page.say(m)
        page.s.close()
    assert Page(port).until(lambda m: m["kind"] == "picture")


def test_the_page_gets_pictures_and_the_buttons_work(port):
    page = Page(port)
    first = page.until(lambda m: m["kind"] == "picture" and m["key"])
    assert first["data"].startswith(b"\0\0\0\1") and 20 < first["sensor"] < 45
    page.say({"fault": "sensor_cut"})
    assert "cable to the sensor was cut" in page.until(lambda m: m["kind"] == "event")["text"]
    page.say({"do": "raw"})
    assert len(page.until(lambda m: m["kind"] == "raw")["data"]) == 640 * 480
    page.say({"do": "power"})
    assert "The power was pulled" in page.until(lambda m: m["kind"] == "event" and "power" in m["text"])["text"]
