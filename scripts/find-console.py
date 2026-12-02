#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Find which local serial adapter is wired to woomera's console (read-only on the host side).

  ./dev.py find-console

- Listens on every /dev/serial/by-id adapter at 115200 while woomera writes a unique marker to its ttyS0.
- Prints the by-id path that saw the marker. Use it as UNVR_CONSOLE_PORT for ./dev.py console.
- Skips ports another process holds (fuser), so a live console of another board is never disturbed.
"""

from __future__ import annotations

import os
import select
import subprocess
import sys
import termios
import time
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _net import WOOMERA_DATA_IP  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("find-console")
BYID = Path("/dev/serial/by-id")
# 40-byte marker at 115200 8N1 takes ~3.5 ms; ssh start-up ~1 s. 4 s = ssh + margin, then give up on the port.
LISTEN_S = 4.0


def open_raw(path: str) -> int:
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    a = termios.tcgetattr(fd)
    a[0] = a[1] = a[3] = 0  # iflag, oflag, lflag: raw
    a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    a[4] = a[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, a)
    termios.tcflush(fd, termios.TCIFLUSH)
    return fd


def busy(path: str) -> bool:
    return bool(
        subprocess.run(["fuser", path], capture_output=True, text=True).stdout.strip()
    )


def main() -> int:
    ports = sorted(str(p) for p in BYID.iterdir()) if BYID.exists() else []
    fds = {}
    for p in ports:
        if busy(p):
            log(f"skip (in use): {p}")
            continue
        try:
            fds[open_raw(p)] = p
        except OSError as e:
            log(f"skip ({e.strerror}): {p}")
    marker = f"AWTO-FIND-CONSOLE-{uuid.uuid4().hex[:12]}"
    subprocess.Popen(
        ["ssh", f"root@{WOOMERA_DATA_IP}", f"echo {marker} > /dev/ttyS0"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    seen = {fd: b"" for fd in fds}
    end = time.monotonic() + LISTEN_S
    while time.monotonic() < end and fds:
        ready, _, _ = select.select(list(fds), [], [], 0.2)
        for fd in ready:
            seen[fd] += os.read(fd, 4096)
    hits = [fds[fd] for fd, buf in seen.items() if marker.encode() in buf]
    for fd, p in fds.items():
        log(f"{p}: {len(seen[fd])} bytes{' <- MARKER' if p in hits else ''}")
        os.close(fd)
    if hits:
        log(f"woomera console: {hits[0]}  (UNVR_CONSOLE_PORT={hits[0]})")
        return 0
    log(f"no adapter saw the marker within {LISTEN_S} s")
    return 1


if __name__ == "__main__":
    sys.exit(main())
