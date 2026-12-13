"""Start and shut down a disposable native OpenNote server."""

import os
import signal
import subprocess


def start_server(argv, **kwargs):
    if os.name == "nt":
        # Keep Ctrl+Break scoped to the fixture process group.
        kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
    return subprocess.Popen(argv, **kwargs)


def request_stop(process):
    if process.poll() is None:
        process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
