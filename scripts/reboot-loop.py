#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Plain `reboot` N times on woomera: each must be a new boot that comes back (#410).

  ./scripts/reboot-loop.py [-n 10]

- Per cycle: snapshot boot_id, `reboot` over ssh, wait for a different boot_id, record time back.
- Console trouble lines (panic/abort) per cycle come from the console log: read it on failure.
- Stops at the first cycle that does not come back inside BACK_CAP_S; a hang there is the result.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _repo import make_log  # noqa: E402

log = make_log("reboot-loop")
SSH = [sys.executable, str(HERE / "ssh-woomera.py"), "--"]
READ = "cat /proc/sys/kernel/random/boot_id; cut -d' ' -f1 /proc/uptime"
# Observed boot to ssh ~50 s (U-Boot DDR train + kernel + systemd); 120 s = 2.4x.
BACK_CAP_S = 120
# ssh read of two /proc files over LAN, expected <3 s.
SSH_CAP_S = 8
POLL_S = 3


def box_id() -> str | None:
    try:
        r = subprocess.run(
            SSH + [READ], capture_output=True, text=True, timeout=SSH_CAP_S
        )
    except subprocess.TimeoutExpired:
        return None
    lines = [x for x in r.stdout.splitlines() if x and not x.startswith("#")]
    return lines[0].strip() if r.returncode == 0 and lines else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-n", type=int, default=10)
    n = ap.parse_args().n
    times = []
    for i in range(1, n + 1):
        old = box_id()
        if not old:
            log(f"cycle {i}: box unreachable before reboot")
            return 2
        subprocess.run(SSH + ["systemctl reboot"], capture_output=True, timeout=30)
        t0 = time.monotonic()
        new = None
        while time.monotonic() - t0 < BACK_CAP_S:
            time.sleep(POLL_S)  # nothing to poll but the network coming back
            new = box_id()
            if new and new != old:
                break
        else:
            log(f"cycle {i}: NOT back after {BACK_CAP_S} s (limit); see console log")
            return 1
        dt = time.monotonic() - t0
        times.append(dt)
        log(f"cycle {i}: new boot {new[:8]} after {dt:.0f} s")
    log(f"{n}/{n} clean; back in {min(times):.0f}-{max(times):.0f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
