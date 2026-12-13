"""Serve the OpenNote browser and relay its board commands through verified native TLS."""

import argparse
import asyncio
from contextlib import suppress
from dataclasses import dataclass
import json
from pathlib import Path
import re
import secrets
import ssl
import struct
import time
from urllib.parse import urlsplit

from aiohttp import WSMsgType, web


ASSETS = Path(__file__).resolve().parent
COOKIE = "__Host-opennote"
FRAME = struct.Struct("!BI")
MAX_PAYLOAD = 10 * 1024 * 1024
HELLO, LOGIN, ERROR = 0x30, 0x31, 0xFF
WEB_REQUESTS = {0x09, 0x16, 0x33, 0x03}


class BackendRejected(Exception):
    def __init__(self, status, message):
        self.status = status
        super().__init__(message)


class BoardConnection:
    def __init__(self, reader, writer):
        self.reader, self.writer = reader, writer

    async def send(self, opcode, value):
        body = json.dumps(value, separators=(",", ":"), allow_nan=False).encode()
        if len(body) > MAX_PAYLOAD:
            raise ValueError("Request exceeds the board protocol limit.")
        self.writer.write(FRAME.pack(opcode, len(body)) + body)
        async with asyncio.timeout(10):
            await self.writer.drain()

    async def receive(self, limit=MAX_PAYLOAD):
        opcode, length = FRAME.unpack(await self.reader.readexactly(FRAME.size))
        if length > limit:
            raise ValueError("Server reply exceeds the board protocol limit.")
        return opcode, json.loads(await self.reader.readexactly(length))

    async def request(self, operation, data):
        await self.send(operation, data)
        opcode, response = await self.receive(4096)
        if opcode == ERROR:
            raise BackendRejected(response.get("errCode", 500), response.get("errorMsg", "Request rejected."))
        if opcode != operation or not isinstance(response, dict):
            raise ValueError("Unexpected authentication reply.")
        return response

    async def close(self):
        self.writer.close()
        with suppress(TimeoutError, OSError):
            async with asyncio.timeout(1):
                await self.writer.wait_closed()


@dataclass
class BrowserSession:
    name: str
    token: str
    expires: int


class Gateway:
    def __init__(self, config, base):
        parsed = urlsplit(config["origin"])
        if (parsed.scheme != "https" or not parsed.hostname or parsed.path or parsed.query or
                parsed.fragment or parsed.username or parsed.password):
            raise ValueError("origin must be an HTTPS origin such as https://localhost:8443.")
        hostname = f"[{parsed.hostname}]" if ":" in parsed.hostname else parsed.hostname
        self.authority = f"{hostname}:{parsed.port}" if parsed.port not in (None, 443) else hostname
        self.origin = f"https://{self.authority}"
        self.host = config.get("listen_address", "127.0.0.1")
        self.port = config.get("port", parsed.port or 443)
        self.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.tls.minimum_version = ssl.TLSVersion.TLSv1_2
        self.tls.load_cert_chain(base / config["certificate"], base / config["private_key"])

        backend = config["backend"]
        self.backend_host = backend["host"]
        self.backend_port = backend["port"]
        self.backend_name = backend.get("server_name", self.backend_host)
        ca = str(base / backend["ca_file"]) if backend.get("ca_file") else None
        self.backend_tls = ssl.create_default_context(cafile=ca)
        self.backend_tls.minimum_version = ssl.TLSVersion.TLSv1_2
        self.sessions = {}
        self.sockets = {}
        self.signins = asyncio.Semaphore(4)

    async def open_backend(self, credentials):
        connection = None
        try:
            async with asyncio.timeout(10):
                reader, writer = await asyncio.open_connection(self.backend_host, self.backend_port,
                    ssl=self.backend_tls, server_hostname=self.backend_name)
                connection = BoardConnection(reader, writer)
                hello = await connection.request(HELLO, {"version": 1})
                if hello.get("version") != 1:
                    raise ValueError("Unsupported board protocol version.")
                login = await connection.request(LOGIN, credentials)
                if (not isinstance(login.get("name"), str) or not isinstance(login.get("token"), str) or
                        not isinstance(login.get("expires_at"), int)):
                    raise ValueError("Invalid native session reply.")
                return connection, login
        except BaseException:
            if connection is not None:
                await connection.close()
            raise

    @web.middleware
    async def origin_guard(self, request, handler):
        if len(request.headers.getall("Host", [])) != 1 or request.host.lower() != self.authority:
            raise web.HTTPForbidden(text="Open the configured HTTPS origin.")
        response = await handler(request)
        if not response.prepared:
            response.headers.update({
                "Cache-Control": "no-store",
                "X-Content-Type-Options": "nosniff",
                "Referrer-Policy": "no-referrer",
                "Content-Security-Policy": (
                    "default-src 'none'; script-src 'self'; style-src 'self'; img-src data:; "
                    f"connect-src 'self' wss://{self.authority}; frame-ancestors 'none'; base-uri 'none'; form-action 'self'"
                ),
            })
        return response

    def same_origin(self, request):
        if request.headers.getall("Origin", []) != [self.origin]:
            raise web.HTTPForbidden(text="Use the configured OpenNote origin.")

    def session(self, request):
        key = request.cookies.get(COOKIE, "")
        session = self.sessions.get(key)
        if session is None or session.expires <= time.time():
            self.sessions.pop(key, None)
            raise web.HTTPUnauthorized(text="Sign in to OpenNote.")
        return key, session

    async def current_session(self, request):
        _, session = self.session(request)
        return web.json_response({"name": session.name, "expires_at": session.expires})

    async def sign_in(self, request):
        self.same_origin(request)
        try:
            user = await request.json()
        except (ValueError, UnicodeError):
            raise web.HTTPBadRequest(text="Use the sign-in form.")
        if (not isinstance(user, dict) or not isinstance(user.get("name"), str) or
                not isinstance(user.get("password"), str) or len(user["name"]) > 32 or
                len(user["password"].encode()) > 1024):
            raise web.HTTPBadRequest(text="Enter your account and password.")
        if self.signins.locked():
            raise web.HTTPTooManyRequests(text="Try signing in again shortly.")
        try:
            async with self.signins:
                native, login = await self.open_backend({"name": user["name"], "password": user["password"]})
                await native.close()
        except BackendRejected as error:
            if error.status == 429:
                raise web.HTTPTooManyRequests(text=str(error))
            raise web.HTTPUnauthorized(text="The account or password was rejected.")
        except (OSError, ValueError, TimeoutError, asyncio.IncompleteReadError):
            raise web.HTTPServiceUnavailable(text="The secure board server is unavailable.")

        now = time.time()
        for stale in [key for key, item in self.sessions.items() if item.expires <= now]:
            self.sessions.pop(stale, None)
        if len(self.sessions) >= 256:
            raise web.HTTPTooManyRequests(text="Try signing in again shortly.")
        old = request.cookies.get(COOKIE)
        if old:
            await self.end_session(old)
        key = secrets.token_urlsafe(32)
        self.sessions[key] = BrowserSession(login["name"], login["token"], login["expires_at"])
        response = web.json_response({"name": login["name"], "expires_at": login["expires_at"]})
        response.set_cookie(COOKIE, key, secure=True, httponly=True, samesite="Strict", path="/",
                            max_age=max(0, login["expires_at"] - int(now)))
        return response

    async def end_session(self, key):
        self.sessions.pop(key, None)
        for socket in list(self.sockets.get(key, ())):
            await socket.close(code=1008, message=b"Signed out.")

    async def sign_out(self, request):
        self.same_origin(request)
        await self.end_session(request.cookies.get(COOKIE, ""))
        response = web.Response(status=204)
        response.set_cookie(COOKIE, "", max_age=0, secure=True, httponly=True, samesite="Strict", path="/")
        return response

    async def websocket(self, request):
        self.same_origin(request)
        key, session = self.session(request)
        try:
            native, _ = await self.open_backend({"token": session.token})
        except BackendRejected:
            await self.end_session(key)
            raise web.HTTPUnauthorized(text="Sign in again to open a board.")
        except (OSError, ValueError, TimeoutError, asyncio.IncompleteReadError):
            raise web.HTTPServiceUnavailable(text="The secure board server is unavailable.")

        socket = web.WebSocketResponse(heartbeat=25, max_msg_size=MAX_PAYLOAD)
        try:
            if key not in self.sessions or session.expires <= time.time():
                raise web.HTTPUnauthorized(text="Sign in again to open a board.")
            await socket.prepare(request)
            self.sockets.setdefault(key, set()).add(socket)
            lifetime = asyncio.timeout(max(0, session.expires - time.time()))
            try:
                async with lifetime:
                    await self.relay(socket, native)
            except (TimeoutError, OSError, ValueError, asyncio.IncompleteReadError):
                pass
            if lifetime.expired() or time.time() >= session.expires:
                await socket.close(code=1008, message=b"Session expired.")
            return socket
        finally:
            if key in self.sockets:
                self.sockets[key].discard(socket)
                if not self.sockets[key]:
                    self.sockets.pop(key)
            await native.close()
            if socket.prepared and not socket.closed:
                await socket.close()

    @staticmethod
    async def relay(socket, native):
        # Native writes are ordered. Keep heartbeats from interleaving frames with edits.
        writer_lock = asyncio.Lock()

        async def commands():
            async for message in socket:
                if message.type != WSMsgType.TEXT:
                    break
                try:
                    data = json.loads(message.data)
                    opcode, body = data["op"], data["body"]
                    if type(opcode) is not int or opcode not in WEB_REQUESTS or not isinstance(body, dict):
                        raise ValueError()
                    if opcode == 0x03 and set(body) != {"cardID", "text", "expectedTextRevision"}:
                        raise ValueError()
                    async with writer_lock:
                        await native.send(opcode, body)
                except (ValueError, KeyError, TypeError):
                    await socket.send_json({"op": ERROR, "body": {"errCode": 400, "errorMsg": "Invalid board command."}})

        async def events():
            while True:
                opcode, body = await native.receive()
                if opcode not in (HELLO, LOGIN):
                    await socket.send_json({"op": opcode, "body": body})

        async def heartbeat():
            while True:
                await asyncio.sleep(30)
                async with writer_lock:
                    await native.send(0, {})

        tasks = {asyncio.create_task(action()) for action in (commands, events, heartbeat)}
        try:
            done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for task in done:
                task.result()
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    def application(self):
        app = web.Application(middlewares=[self.origin_guard], client_max_size=8192)
        app.router.add_get("/api/session", self.current_session)
        app.router.add_post("/api/session", self.sign_in)
        app.router.add_delete("/api/session", self.sign_out)
        app.router.add_get("/api/board-socket", self.websocket)
        for route, name in (("/", "index.html"), ("/board/{id}", "index.html"),
                            ("/app.js", "app.js"), ("/app.css", "app.css")):
            async def asset(request, name=name):
                if "id" in request.match_info and not re.fullmatch(r"[1-9][0-9]{0,9}", request.match_info["id"]):
                    raise web.HTTPNotFound()
                return web.FileResponse(ASSETS / name)
            app.router.add_get(route, asset)

        async def close_clients(_):
            for key in list(self.sockets):
                await self.end_session(key)
        app.on_shutdown.append(close_clients)
        return app


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, required=True)
    options = parser.parse_args()
    path = options.config.resolve()
    gateway = Gateway(json.loads(path.read_text()), path.parent)
    web.run_app(gateway.application(), host=gateway.host, port=gateway.port, ssl_context=gateway.tls, access_log=None)


if __name__ == "__main__":
    main()
