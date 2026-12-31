#!/usr/bin/env python3
"""
Short check of a simulator program before it is handed out: does it start the way Teslaterm starts it and answer?

    python3 simulator/tests/smoke.py simulator/build/release/ud3sim-x86_64-linux

Starts it on a free port (--port 0 --no-pty), waits for its line "UD3SIM_PORT=<n>", then talks MIN to it with the client
of test_min_udp.py: the session handshake, the info event and the features, which must name the version in the
program's manifest (<program>.json, if there is one). Exit status 0 if all of that works.
"""

import json
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_min_udp as udp  # noqa: E402

START_TIMEOUT = 20.0


def wait_for_port(proc: subprocess.Popen, output: list) -> int:
    lines: queue.Queue = queue.Queue()

    def read() -> None:
        # The console can end a line with a lone \r
        for line in proc.stdout:
            output.append(line)
            lines.put(line)
        lines.put(None)

    threading.Thread(target=read, daemon=True).start()
    end = time.monotonic() + START_TIMEOUT
    while time.monotonic() < end:
        try:
            line = lines.get(timeout=0.5)
        except queue.Empty:
            continue
        if line is None:
            raise RuntimeError(f"it stopped at once (exit code {proc.wait()})")
        found = re.search(r"UD3SIM_PORT=(\d+)", line)
        if found:
            return int(found.group(1))
    raise RuntimeError(f"it printed no UD3SIM_PORT line within {START_TIMEOUT:.0f} s")


def features(client: udp.MinUdpClient) -> dict:
    """What the UD3 reports about itself ("name=value" each); it sends that after a terminal channel was opened"""
    result = {}
    end = time.monotonic() + 5
    while time.monotonic() < end and "fw_version" not in result:
        client.recv(0.3)
        for frame in client.received:
            if frame.app_id == udp.MIN_ID_FEATURE:
                name, _, value = frame.payload.decode("ascii", "replace").strip("\0\r\n").partition("=")
                result[name] = value
    return result


def check(program: Path) -> None:
    manifest_file = Path(str(program) + ".json")
    manifest = json.loads(manifest_file.read_text()) if manifest_file.exists() else None
    output: list = []
    with tempfile.TemporaryDirectory(prefix="ud3-smoke-") as folder:
        # Its console reads stdin: an open pipe, as from Teslaterm
        proc = subprocess.Popen([str(program), "--port", "0", "--no-pty"], cwd=folder, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8", errors="replace")
        try:
            port = wait_for_port(proc, output)
            print(f"started, UDP port {port}")
            client = udp.MinUdpClient("127.0.0.1", port)
            try:
                if not udp.wait_ready(client):
                    raise RuntimeError("it doesn't answer MIN frames")
                print("answers MIN frames")
                client.connect_socket(0, b"smoke")
                found = features(client)
                print("reports", ", ".join(f"{k}={v}" for k, v in found.items() if k.startswith("fw_")))
                if manifest and found.get("fw_version") != manifest["version"]:
                    raise RuntimeError(f"it reports version {found.get('fw_version')}, its manifest says "
                                       f"{manifest['version']}")
                client.disconnect_socket(0)
            finally:
                client.close()
        except Exception:
            print("--- its output ---\n" + "".join(output[-30:]))
            raise
        finally:
            udp.stop_simulator(proc)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    try:
        check(Path(sys.argv[1]).resolve())
    except Exception as exc:  # noqa: BLE001
        sys.exit(f"FAILED: {exc}")
    print("OK")
