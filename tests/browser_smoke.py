"""Exercise the HTTPS browser gateway against an isolated native OpenNote server."""

import argparse
import asyncio
from contextlib import contextmanager
import json
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import time

from aiohttp import ClientSession, WSServerHandshakeError, WSMsgType

from access_smoke import PASSWORD, ROOT, add_accounts, certificates, configuration, login, problem, server
from release_smoke import receive, request, unused_port


@contextmanager
def web_process(config, gateway):
    with config.with_name("gateway.log").open("w") as log:
        process = subprocess.Popen([sys.executable, "-B", gateway, "--config", config], stdout=log,
                                   stderr=subprocess.STDOUT)
        try:
            yield
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise


async def websocket_reply(socket, operation):
    async with asyncio.timeout(5):
        while True:
            reply = await socket.receive_json()
            if reply["op"] not in {0x0A, 0x0B, 0x20}:
                assert reply["op"] == operation, reply
                return reply["body"]


async def command(socket, operation, payload, expected=None):
    await socket.send_json({"op": operation, "body": payload})
    return await websocket_reply(socket, operation if expected is None else expected)


async def fail_upgrade(browser, endpoint, ca, origin, status):
    try:
        socket = await browser.ws_connect(endpoint, ssl=ca, origin=origin)
    except WSServerHandshakeError as error:
        assert error.status == status, (error.status, status)
    else:
        await socket.close()
        raise AssertionError("Unexpected WebSocket access.")


async def sign_in(browser, origin, ca, account):
    async with browser.post(origin + "/api/session", ssl=ca,
                            headers={"Origin": origin}, json={"name": account, "password": PASSWORD}) as response:
        result = await response.json()
        cookie = response.cookies["__Host-opennote"]
        assert response.status == 200 and result["name"] == account and "token" not in result
        assert cookie["secure"] and cookie["httponly"] and cookie["samesite"] == "Strict"
        return result["expires_at"]


async def verify_web(origin, ca, native, board, card, editor_invite, viewer_invite):
    ws_path = origin.replace("https:", "wss:") + "/api/board-socket"
    url = origin + "/board/" + str(board)
    tls = ssl.create_default_context(cafile=str(ca))
    async with ClientSession() as browser:
        async with asyncio.timeout(8):
            while True:
                try:
                    async with browser.get(url, ssl=tls) as response:
                        assert response.status == 200 and "Sign in to OpenNote" in await response.text()
                    break
                except OSError:
                    await asyncio.sleep(.07)

        await fail_upgrade(browser, ws_path, tls, origin, 401)
        async with browser.post(origin + "/api/session", ssl=tls, headers={"Origin": "https://other.invalid"},
                                json={"name": "editor", "password": PASSWORD}) as response:
            assert response.status == 403
        expires = await sign_in(browser, origin, tls, "editor")
        await fail_upgrade(browser, ws_path, tls, "https://other.invalid", 403)
        async with browser.ws_connect(ws_path, ssl=tls, origin=origin) as client:
            assert (await command(client, 0x16, {}, 0x17))["boards"] == []
            assert (await command(client, 0x33, {"code": editor_invite}))["boardID"] == board
            current = await command(client, 0x09, {"boardID": board})
            assert current["role"] == "editor"
            revision = current["cards"][0]["textRevision"]
            edited = await command(client, 0x03, {"cardID": card, "text": "From browser",
                                                 "expectedTextRevision": revision})
            while True:
                opcode, event = receive(native)
                if opcode not in {0x0A, 0x0B, 0x20}:
                    break
            assert opcode == 0x03 and event["text"] == edited["text"] == "From browser"
            request(native, 0x03, {"cardID": card, "text": "From native",
                                   "expectedTextRevision": edited["textRevision"]}, 0x03)
            latest = await websocket_reply(client, 0x03)
            assert latest["text"] == "From native"
            conflict = await command(client, 0x03, {"cardID": card, "text": "Stale edit",
                                                   "expectedTextRevision": revision}, 0xFF)
            problem(conflict, 409)
            assert conflict["currentText"] == "From native"

        async with ClientSession() as other:
            await sign_in(other, origin, tls, "viewer")
            async with other.ws_connect(ws_path, ssl=tls, origin=origin) as viewer:
                await command(viewer, 0x33, {"code": viewer_invite})
                snapshot = await command(viewer, 0x09, {"boardID": board})
                assert snapshot["role"] == "viewer" and snapshot["cards"][0]["text"] == "From native"
                denied = await command(viewer, 0x03, {"cardID": card, "text": "Would be invalid",
                                                     "expectedTextRevision": latest["textRevision"]}, 0xFF)
                problem(denied, 403)

        async with browser.ws_connect(ws_path, ssl=tls, origin=origin) as reconnected:
            snapshot = await command(reconnected, 0x09, {"boardID": board})
            assert snapshot["cards"][0]["text"] == "From native"
            await asyncio.sleep(max(0, expires - time.time()) + .2)
            async with asyncio.timeout(5):
                while True:
                    end = await reconnected.receive()
                    if end.type != WSMsgType.TEXT:
                        break
            assert end.type in {WSMsgType.CLOSE, WSMsgType.CLOSED, WSMsgType.CLOSING}
        await fail_upgrade(browser, ws_path, tls, origin, 401)


def verify(binary, gateway, root):
    cert = certificates(root / "tls")
    config_path, config = configuration(root / "native", cert, session_seconds=10)
    add_accounts(binary, config_path, "owner", "editor", "viewer")
    port = config["port"]
    web_port = unused_port()
    origin = f"https://localhost:{web_port}"
    browser = root / "browser.json"
    browser.write_text(json.dumps({
        "origin": origin,
        "certificate": str(cert / "server.pem"),
        "private_key": str(cert / "server.key"),
        "backend": {"host": "127.0.0.1", "port": port, "server_name": "localhost", "ca_file": str(cert / "ca.pem")},
    }))
    with server(binary, config_path, "native"):
        with login(port, cert / "ca.pem", "owner")[0] as native:
            board = request(native, 0x18, {}, 0x09)["boardID"]
            card = request(native, 0x04, {"x": 12, "y": 15, "text": "Test card"}, 0x04)["cardID"]
            editor_invite = request(native, 0x32, {"boardID": board, "role": "editor"}, 0x32)["code"]
            viewer_invite = request(native, 0x32, {"boardID": board, "role": "viewer"}, 0x32)["code"]
            with web_process(browser, gateway):
                asyncio.run(verify_web(origin, cert / "ca.pem", native, board, card, editor_invite, viewer_invite))
    print("PASS HTTPS board link, cookies and Origin, native/browser edits, conflict, viewer access, and reconnect/expiry")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=ROOT / "OpenNoteServer")
    parser.add_argument("--gateway", type=Path, default=ROOT / "web/gateway.py")
    parser.add_argument("--output-dir", type=Path)
    options = parser.parse_args()
    root = options.output_dir.resolve() if options.output_dir else Path(tempfile.mkdtemp(prefix="opennote-browser-smoke-"))
    root.mkdir(parents=True, exist_ok=True)
    print(f"Evidence directory: {root}", flush=True)
    verify(options.server.resolve(), options.gateway.resolve(), root)


if __name__ == "__main__":
    main()
