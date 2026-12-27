"""Just enough web server for one page: HTTP and WebSocket (RFC 6455) on asyncio, with nothing to install."""

import asyncio
import base64
import hashlib
import json
from collections.abc import Awaitable, Callable
from pathlib import Path

TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8", ".css": "text/css; charset=utf-8", ".svg": "image/svg+xml"}


class Client:
    def __init__(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        self.reader, self.writer = reader, writer

    def behind(self) -> bool:
        return self.writer.transport.get_write_buffer_size() > 1 << 20

    def send(self, data: bytes | dict) -> None:
        if self.writer.is_closing():
            return
        kind, data = (0x81, json.dumps(data).encode()) if isinstance(data, dict) else (0x82, data)
        n = len(data)
        size = bytes([n]) if n < 126 else b"\x7e" + n.to_bytes(2) if n < 65536 else b"\x7f" + n.to_bytes(8)
        self.writer.write(bytes([kind]) + size + data)

    async def messages(self):
        while True:
            a, b = await self.reader.readexactly(2)
            n = b & 127
            if n >= 126:
                n = int.from_bytes(await self.reader.readexactly(2 if n == 126 else 8))
            if not b & 128 or n > 4096:
                return  # browsers always mask, and nothing they say here is long
            mask, body = await self.reader.readexactly(4), await self.reader.readexactly(n)
            body = bytes(c ^ mask[i & 3] for i, c in enumerate(body))
            if a & 15 == 8:
                return
            if a & 15 == 9:
                self.writer.write(bytes([0x8A, n]) + body)
            if a & 15 == 1:
                yield json.loads(body)


class Server:
    def __init__(
        self, folder: Path, joined: Callable[[Client], None], heard: Callable[[Client, dict], Awaitable[None]], webcam: Callable[[bytes], None]
    ):
        self.folder, self.joined, self.heard, self.webcam = folder, joined, heard, webcam
        self.clients: set[Client] = set()

    async def start(self, port: int) -> None:
        self.port = port
        await asyncio.start_server(self._connection, "127.0.0.1", port, limit=1 << 21)

    def tell(self, data: bytes | dict) -> None:
        for c in self.clients:
            if not c.behind():
                c.send(data)

    async def _connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        try:
            while await self._request(reader, writer):
                pass
        except (asyncio.IncompleteReadError, asyncio.LimitOverrunError, ConnectionError, ValueError, UnicodeDecodeError):
            pass
        finally:
            writer.close()

    async def _request(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> bool:
        head = (await reader.readuntil(b"\r\n\r\n")).decode("latin1").split("\r\n")
        method, path, _ = head[0].split(" ")
        fields = {k.lower(): v.strip() for k, _, v in (line.partition(":") for line in head[1:] if line)}
        # Another web page in the same browser could reach this port. Only our own page may use it.
        mine = {f"http://{host}:{self.port}" for host in ("127.0.0.1", "localhost")}
        if fields.get("host", "").rpartition(":")[0] not in ("127.0.0.1", "localhost") or fields.get("origin", next(iter(mine))) not in mine:
            writer.write(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
            return False
        if path == "/live" and "sec-websocket-key" in fields:
            accept = base64.b64encode(hashlib.sha1((fields["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            writer.write(
                f"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\n\r\n".encode()
            )
            client = Client(reader, writer)
            self.clients.add(client)
            try:
                self.joined(client)
                async for m in client.messages():
                    await self.heard(client, m)
            finally:
                self.clients.discard(client)
            return False
        body = await reader.readexactly(min(int(fields.get("content-length", 0)), 1 << 21))
        if method == "POST" and path == "/webcam":
            self.webcam(body)
            writer.write(b"HTTP/1.1 204 No Content\r\n\r\n")
            return True
        file = self.folder / ("index.html" if path == "/" else path.partition("?")[0].lstrip("/"))
        if method != "GET" or file.resolve().parent != self.folder.resolve() or file.suffix not in TYPES or not file.is_file():
            writer.write(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
            return True
        data = file.read_bytes()
        writer.write(
            f"HTTP/1.1 200 OK\r\nContent-Type: {TYPES[file.suffix]}\r\nContent-Length: {len(data)}\r\nCache-Control: no-store\r\n\r\n".encode() + data
        )
        await writer.drain()
        return True
