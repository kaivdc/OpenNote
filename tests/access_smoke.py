"""Verify native TLS, protected board access, and the local admin dashboard."""

import argparse
from contextlib import contextmanager
import http.client
import json
from pathlib import Path
import socket
import ssl
import subprocess
import tempfile
import time

from release_smoke import HEADER, receive, request, unused_port, wait_status
from server_process import request_stop, start_server


ROOT = Path(__file__).resolve().parents[1]
PASSWORD = "fixture-password-42"
HELLO, LOGIN, ERROR = 0x30, 0x31, 0xFF


def certificates(root):
    """Make a disposable CA and a certificate with a localhost DNS identity."""
    root.mkdir()
    def openssl(*args):
        subprocess.run(["openssl", *args], cwd=root, check=True, capture_output=True, timeout=20)
    openssl("req", "-x509", "-newkey", "rsa:2048", "-noenc", "-days", "2", "-subj", "/CN=OpenNote fixture CA",
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign",
            "-addext", "subjectKeyIdentifier=hash", "-keyout", "ca.key", "-out", "ca.pem")
    openssl("req", "-new", "-newkey", "rsa:2048", "-noenc", "-subj", "/CN=localhost",
            "-keyout", "server.key", "-out", "request.pem")
    (root / "extensions").write_text("subjectAltName=DNS:localhost\nextendedKeyUsage=serverAuth\n"
        "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\n"
        "subjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid,issuer\n")
    openssl("x509", "-req", "-in", "request.pem", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial",
            "-out", "server.pem", "-days", "2", "-extfile", "extensions")
    return root


def configuration(root, certificate, **overrides):
    root.mkdir()
    config = {
        "port": unused_port(),
        "database_path": "opennote.db",
        "status_path": "status.json",
        "log_path": None,
        **overrides,
    }
    if certificate:
        config["tls"] = {"certificate": str(certificate / "server.pem"),
                         "private_key": str(certificate / "server.key")}
    path = root / "server.json"
    path.write_text(json.dumps(config))
    return path, config


@contextmanager
def server(binary, config, label):
    with config.with_name(label + ".log").open("w") as log:
        process = start_server([binary, "--config", config], cwd=config.parent, stdout=log, stderr=subprocess.STDOUT)
        try:
            def ready(data):
                if process.poll() is not None:
                    raise AssertionError(config.with_name(label + ".log").read_text())
                return data["pid"] == process.pid and data["state"] == "ready"
            wait_status(config.with_name("status.json"), ready)
            yield
        finally:
            try:
                request_stop(process)
                process.wait(timeout=8)
            except (OSError, subprocess.TimeoutExpired):
                process.kill()
                process.wait()
                raise
    assert process.returncode == 0


def run(binary, config, *args, password=None):
    return subprocess.run([binary, "--config", config, *args], cwd=config.parent, text=True,
                          input=password + "\n" if password else None, capture_output=True, timeout=10)


def add_accounts(binary, config, *names):
    for name in names:
        result = run(binary, config, "--add-user", name, password=PASSWORD)
        assert result.returncode == 0, result.stderr
        assert PASSWORD not in result.stdout and PASSWORD not in result.stderr


def tls_peer(port, ca, name="localhost"):
    context = ssl.create_default_context(cafile=str(ca) if ca else None)
    sock = socket.create_connection(("127.0.0.1", port), timeout=4)
    try:
        return context.wrap_socket(sock, server_hostname=name)
    except Exception:
        sock.close()
        raise


def login(port, ca, name=None, token=None):
    peer = tls_peer(port, ca)
    try:
        assert request(peer, HELLO, {"version": 1}, HELLO)["version"] == 1
        credentials = {"token": token} if token else {"name": name, "password": PASSWORD}
        return peer, request(peer, LOGIN, credentials, LOGIN)
    except Exception:
        peer.close()
        raise


def problem(reply, code):
    assert reply["errCode"] == code, reply


def admin_get(port, path, headers=None):
    with http_client(port) as connection:
        connection.request("GET", path, headers=headers or {})
        response = connection.getresponse()
        return response.status, response.read()


@contextmanager
def http_client(port):
    client = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        yield client
    finally:
        client.close()


def verify(binary, root):
    cert = certificates(root / "certificates")
    ca = cert / "ca.pem"
    admin = unused_port()
    config_path, config = configuration(root / "state", None, admin={"port": admin})
    port = config["port"]
    config_path.write_text(json.dumps({**config, "admin": {"listen_address": "0.0.0.0", "port": admin}}))
    nonlocal_admin = run(binary, config_path)
    assert nonlocal_admin.returncode != 0 and "admin address must be IPv4 loopback" in nonlocal_admin.stderr
    config_path.write_text(json.dumps(config))
    with server(binary, config_path, "legacy"):
        assert admin_get(admin, "/")[0] == 200
        status, data = admin_get(admin, "/api/status")
        assert status == 200 and json.loads(data)["last_backup"]["state"] == "never"
        assert admin_get(admin, "/api/status", {"Host": "elsewhere.invalid"})[0] == 403
        assert admin_get(admin, "/api/status", {"Origin": "http://elsewhere.invalid"})[0] == 403
        with socket.create_connection(("127.0.0.1", port), timeout=3) as old:
            board = request(old, 0x18, {}, 0x09)
            board_id = board["boardID"]
            card = request(old, 0x04, {"x": 12, "y": 24, "text": "Existing board"}, 0x04)
            card_id = card["cardID"]
            status, data = admin_get(admin, "/api/status")
            state = json.loads(data)
            assert status == 200 and state["connected_clients"] == 1 and state["saved_boards"] == 1
            backup = run(binary, config_path, "--backup", str(root / "legacy-backup.db"))
            assert backup.returncode == 0, backup.stderr
            assert json.loads(admin_get(admin, "/api/status")[1])["last_backup"]["state"] == "succeeded"
        wait_status(config_path.with_name("status.json"), lambda value: value["connected_clients"] == 0)

    print("PASS local dashboard, backup and connection counts, and origin checks", flush=True)
    add_accounts(binary, config_path, "owner", "editor", "viewer", "unrelated")
    config["tls"] = {"certificate": str(cert / "server.pem"), "private_key": str(cert / "server.key")}
    config_path.write_text(json.dumps({**config, "status_path": str(cert / "server.key")}))
    conflicting_state = run(binary, config_path)
    assert conflicting_state.returncode != 0 and "TLS credential files must be outside" in conflicting_state.stderr
    config_path.write_text(json.dumps(config))
    unassigned = run(binary, config_path)
    assert unassigned.returncode != 0 and "legacy_owner" in unassigned.stderr
    config["legacy_owner"] = "owner"
    config_path.write_text(json.dumps(config))

    with server(binary, config_path, "secure"):
        for ca_path, name in ((None, "localhost"), (ca, "127.0.0.1")):
            try:
                tls_peer(port, ca_path, name).close()
            except ssl.SSLCertVerificationError:
                pass
            else:
                raise AssertionError("TLS accepted an untrusted certificate or invalid name.")
        with socket.create_connection(("127.0.0.1", port), timeout=3) as plain:
            try:
                plain.sendall(HEADER.pack(0x16, 2) + b"{}")
                reply = plain.recv(5)
            except (ConnectionResetError, BrokenPipeError):
                reply = b""
            assert not reply or reply[0] != 0x17
        with tls_peer(port, ca) as incompatible:
            problem(request(incompatible, HELLO, {"version": 2}, ERROR), 426)
        with tls_peer(port, ca) as unsigned:
            request(unsigned, HELLO, {"version": 1}, HELLO)
            problem(request(unsigned, 0x16, {}, ERROR), 401)

        with login(port, ca, "owner")[0] as owner, login(port, ca, "unrelated")[0] as outsider, \
                login(port, ca, "editor")[0] as editor, login(port, ca, "viewer")[0] as viewer:
            original = request(owner, 0x09, {"boardID": board_id}, 0x09)
            assert original["role"] == "owner" and original["cards"][0]["text"] == "Existing board"
            assert request(outsider, 0x16, {}, 0x17)["boards"] == []
            problem(request(outsider, 0x09, {"boardID": board_id}, ERROR), 403)

            for scope, peer in (("editor", editor), ("viewer", viewer)):
                invite = request(owner, 0x32, {"boardID": board_id, "role": scope}, 0x32)
                assert request(peer, 0x33, {"code": invite["code"]}, 0x33)["boardID"] == board_id
                assert request(peer, 0x09, {"boardID": board_id}, 0x09)["role"] == scope
                problem(request(outsider, 0x33, {"code": invite["code"]}, ERROR), 404)

            revoked = request(owner, 0x32, {"boardID": board_id, "role": "viewer"}, 0x32)
            request(owner, 0x34, {"boardID": board_id, "inviteID": revoked["inviteID"]}, 0x34)
            problem(request(outsider, 0x33, {"code": revoked["code"]}, ERROR), 404)
            expires = request(owner, 0x32, {"boardID": board_id, "role": "viewer", "lifetime": 1}, 0x32)
            time.sleep(max(0, expires["expires_at"] - time.time()) + 0.1)
            problem(request(outsider, 0x33, {"code": expires["code"]}, ERROR), 404)

            update = {"cardID": card_id, "text": "Collaborative edit",
                      "expectedTextRevision": original["cards"][0]["textRevision"]}
            problem(request(viewer, 0x03, update, ERROR), 403)
            problem(request(editor, 0x19, {"boardID": board_id}, ERROR), 403)
            problem(request(editor, 0x14, {"boardName": "Owner only"}, ERROR), 403)
            accepted = request(editor, 0x03, update, 0x03)
            for peer in (owner, viewer):
                while True:
                    outstanding, data = receive(peer)
                    if outstanding not in {0x0A, 0x0B, 0x20}:
                        break
                assert outstanding == 0x03 and data["revision"] == accepted["revision"]
            request(owner, 0x35, {"boardID": board_id, "name": "editor", "role": "none"}, 0x35)
            assert editor.recv(1) == b""
            with login(port, ca, "editor")[0] as reconnected:
                assert request(reconnected, 0x16, {}, 0x17)["boards"] == []

            # Unrelated boards can use matching titles without revealing private titles.
            extra = request(outsider, 0x18, {}, 0x09)
            assert request(outsider, 0x14, {"boardName": original["boardName"]}, 0x15)["boardID"] == extra["boardID"]
            assert [entry["boardID"] for entry in request(outsider, 0x16, {}, 0x17)["boards"]] == [extra["boardID"]]

        initiating, identity = login(port, ca, "viewer")
        initiating.close()
        with login(port, ca, token=identity["token"])[0] as resumed:
            assert request(resumed, 0x09, {"boardID": board_id}, 0x09)["role"] == "viewer"

    config_path.write_text(json.dumps({key: value for key, value in config.items() if key != "tls"}))
    downgrade = run(binary, config_path)
    assert downgrade.returncode != 0 and "requires a TLS listener" in downgrade.stderr

    config["session_seconds"] = 5
    config_path.write_text(json.dumps(config))
    with server(binary, config_path, "restarted"):
        who, identity = login(port, ca, "viewer")
        with who:
            actual = request(who, 0x09, {"boardID": board_id}, 0x09)
            assert actual["role"] == "viewer" and actual["cards"][0]["text"] == "Collaborative edit"
            who.settimeout(8)
            assert who.recv(1) == b""
        with tls_peer(port, ca) as stale:
            request(stale, HELLO, {"version": 1}, HELLO)
            problem(request(stale, LOGIN, {"token": identity["token"]}, ERROR), 401)

    print("PASS verified TLS, versioning, invitations, live role revocation, protected upgrade, and session expiry", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=ROOT / "OpenNoteServer")
    parser.add_argument("--output-dir", type=Path)
    options = parser.parse_args()
    root = options.output_dir.resolve() if options.output_dir else Path(tempfile.mkdtemp(prefix="opennote-access-smoke-"))
    root.mkdir(parents=True, exist_ok=True)
    print(f"Evidence directory: {root}", flush=True)
    verify(options.server.resolve(), root)


if __name__ == "__main__":
    main()
