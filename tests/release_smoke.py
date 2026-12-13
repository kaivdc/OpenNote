"""Exercise the server's release configuration, shared media, and online recovery."""

import argparse
import base64
from contextlib import closing, contextmanager
import json
from pathlib import Path
import shutil
import socket
import sqlite3
import struct
import subprocess
import tempfile
import time


REPO = Path(__file__).resolve().parents[1]
HEADER = struct.Struct("!BI")
PRESENCE = {0x0A, 0x0B, 0x20}


def read_exact(peer, length):
    data = bytearray()
    while len(data) < length:
        part = peer.recv(length - len(data))
        if not part:
            raise AssertionError("The server closed before sending a complete frame.")
        data.extend(part)
    return data


def receive(peer):
    opcode, size = HEADER.unpack(read_exact(peer, HEADER.size))
    assert size <= 10 * 1024 * 1024, size
    return opcode, json.loads(read_exact(peer, size))


def request(peer, opcode, body, expected):
    payload = json.dumps(body, separators=(",", ":")).encode()
    peer.sendall(HEADER.pack(opcode, len(payload)) + payload)
    while True:
        received, reply = receive(peer)
        if received not in PRESENCE:
            break
    assert received == expected, (expected, received, reply)
    return reply


def unused_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def connect(port):
    return socket.create_connection(("127.0.0.1", port), timeout=4)


def wait_status(path, predicate):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if path.exists():
            data = json.loads(path.read_text())
            if predicate(data):
                return data
        time.sleep(0.05)
    raise AssertionError(f"Expected status did not appear at {path}.")


def configuration(root, port):
    root.mkdir()
    config = root / "server.json"
    data = {
        "port": port,
        "advertised_host": "notes.example.test",
        "advertised_port": 5440,
        "database_path": "state/opennote.db",
        "status_path": "state/status.json",
        "log_path": "state/opennote.log",
    }
    config.write_text(json.dumps(data))
    return config, root / "state"


@contextmanager
def run_server(binary, config, state, out_dir, label):
    with (out_dir / f"{label}.log").open("w") as log:
        process = subprocess.Popen([binary, "--config", config], cwd=out_dir, stdout=log,
                                   stderr=subprocess.STDOUT)
        try:
            ready = wait_status(state / "status.json",
                                lambda status: status["pid"] == process.pid and status["state"] == "ready")
            assert ready["board_listener"]["host"] == "127.0.0.1"
            assert ready["share_endpoint"] == {"host": "notes.example.test", "port": 5440}
            assert ready["database_path"] == str(state / "opennote.db")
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
    assert process.returncode == 0
    stopped = json.loads((state / "status.json").read_text())
    assert stopped["state"] == "stopped" and stopped["connected_clients"] == 0


def verify(binary, root):
    port = unused_port()
    config, state = configuration(root / "original", port)
    invalid = root / "invalid.json"
    invalid.write_text(json.dumps({"listen_address": "0.0.0.0", "port": port}))
    rejected = subprocess.run([binary, "--config", invalid], cwd=root, capture_output=True, text=True, timeout=4)
    assert rejected.returncode != 0 and "trusted_lan" in rejected.stderr
    assert not (root / "opennote.db").exists()

    artwork = REPO / "resources/icons/upload_icon.png"
    embedded = "data:image/png;base64," + base64.b64encode(artwork.read_bytes()).decode()
    status_file = state / "status.json"
    with run_server(binary, config, state, root, "original"):
        with connect(port) as owner, connect(port) as peer:
            board = request(owner, 0x18, {}, 0x09)
            board_id = board["boardID"]
            request(peer, 0x09, {"boardID": board_id}, 0x09)
            created = request(owner, 0x04, {"x": 10, "y": 20, "text": "image card", "mediaURL": embedded}, 0x04)
            card_id = created["cardID"]
            event, image_update = receive(peer)
            assert event == 0x04 and image_update["cardID"] == card_id and image_update["mediaURL"] == embedded
            peer_snapshot = request(peer, 0x09, {"boardID": board_id}, 0x09)
            assert peer_snapshot["cards"][0]["mediaURL"] == embedded
            owner_snapshot = request(owner, 0x09, {"boardID": board_id}, 0x09)

            bad_image = "data:image/png;base64," + base64.b64encode(b"ordinary non-image bytes").decode()
            for value in (bad_image, "https://example.invalid/old-image.png"):
                error = request(owner, 0x03, {"cardID": card_id, "mediaURL": value,
                                               "text": "edit must remain atomic",
                                               "expectedTextRevision": created["textRevision"]}, 0xFF)
                assert error["errCode"] == 400
            over_limit = "data:image/png;base64," + base64.b64encode(bytes(6 * 1024 * 1024 + 1)).decode()
            error = request(owner, 0x03, {"cardID": card_id, "mediaURL": over_limit}, 0xFF)
            assert error["errCode"] == 400

            current = request(owner, 0x09, {"boardID": board_id}, 0x09)
            assert current["revision"] == owner_snapshot["revision"] and current["cards"] == owner_snapshot["cards"]
            status = wait_status(status_file, lambda item: item["connected_clients"] == 2 and item["saved_boards"] == 1)
            assert status["last_backup"]["state"] == "never"

        second = subprocess.run([binary, "--config", config], cwd=root, capture_output=True, text=True, timeout=4)
        assert second.returncode != 0 and "Could not lock the board database" in second.stderr

    # This update stands in for an existing database created before shared-media checks.
    reference = "file:///tmp/opennote-legacy-fixture.png"
    with closing(sqlite3.connect(state / "opennote.db")) as database, database:
        database.execute("UPDATE cards SET media_url=? WHERE board_id=? AND card_id=?",
                         (reference, board_id, card_id))

    backup = root / "snapshot.db"
    with run_server(binary, config, state, root, "restart"):
        with connect(port) as owner:
            board = request(owner, 0x09, {"boardID": board_id}, 0x09)
            card = board["cards"][0]
            assert card["cardID"] == card_id and card["mediaURL"] == reference
            request(owner, 0x03, {"cardID": card_id, "text": "legacy reference retained",
                                   "expectedTextRevision": card["textRevision"]}, 0x03)

            attempt = subprocess.run([binary, "--config", config, "--backup", backup],
                                     cwd=root, capture_output=True, text=True, timeout=12)
            assert attempt.returncode == 0, attempt.stderr
            assert wait_status(status_file, lambda item: item["last_backup"]["state"] == "succeeded")
            original_backup = backup.read_bytes()
            collision = subprocess.run([binary, "--config", config, "--backup", backup],
                                       cwd=root, capture_output=True, text=True, timeout=5)
            assert collision.returncode != 0 and backup.read_bytes() == original_backup

    restore_port = unused_port()
    restore_config, restore_state = configuration(root / "restored", restore_port)
    restore_state.mkdir()
    shutil.copyfile(backup, restore_state / "opennote.db")
    with run_server(binary, restore_config, restore_state, root, "restore"):
        with connect(restore_port) as peer:
            board = request(peer, 0x09, {"boardID": board_id}, 0x09)
            assert board["boardID"] == board_id
            card = board["cards"][0]
            assert card["cardID"] == card_id and card["text"] == "legacy reference retained"
            assert card["mediaURL"] == reference

    print("PASS server configuration, status, media validation, restart, live backup, and fresh restore")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=REPO / "OpenNoteServer")
    parser.add_argument("--output-dir", type=Path)
    args = parser.parse_args()
    root = args.output_dir.resolve() if args.output_dir else Path(tempfile.mkdtemp(prefix="opennote-release-test-"))
    root.mkdir(parents=True, exist_ok=True)
    if any(root.iterdir()):
        parser.error("Choose an empty output directory.")
    print(f"Evidence directory: {root}", flush=True)
    verify(args.server.resolve(), root)


if __name__ == "__main__":
    main()
