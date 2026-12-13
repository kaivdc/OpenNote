"""Check an extracted Windows bundle with the toolchain removed from PATH."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile

from release_smoke import verify


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    options = parser.parse_args()
    if os.name != "nt":
        parser.error("Run this check on Windows.")

    system = Path(os.environ["SystemRoot"])
    os.environ["PATH"] = os.pathsep.join(map(str, [system / "System32", system]))
    with tempfile.TemporaryDirectory(prefix="OpenNote Windows package ") as temporary:
        work = Path(temporary)
        with ZipFile(options.archive) as archive:
            archive.extractall(work)
        app = work / "opennote"
        assert (app / "resources/icons/upload_icon.png").is_file()
        assert (app / "Start-OpenNote-Server.cmd").is_file()
        assert (app / "licenses/components.txt").is_file()
        subprocess.run([app / "OpenNoteClient.exe", "--help"], cwd=work, check=True, timeout=8)
        state = work / "test state"
        state.mkdir()
        verify(app / "OpenNoteServer.exe", state)
    print("PASS native Windows package without the build toolchain in PATH")


if __name__ == "__main__":
    main()
