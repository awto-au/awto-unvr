#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Repeat `ddrtrain <rate> hold [mib N]` from a fresh awto-uboot and tally PASS/FAIL (#393).

  ./dev.py ddrtrain-sweep RATE [--runs N] [--mib N]

- Each run: `uboot-test --cold` (power-cycle, land at awto-nas#), then `ddrtrain` over the console.
- Per run: RESULT line, al_ddr_init return + time, memtest errors. Log: tmp/logs/ddrtrain-sweep-<stamp>.log.
- A run that never prints RESULT (watchdog reset, hang, landing failure) counts as NO-RESULT.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _repo import REPO, make_log  # noqa: E402

log = make_log("ddrtrain-sweep")
LAND_LIMIT_S = (
    150  # power-cycle + stock catch + tftp + chainload measured ~60 s cold; 2.5x
)
# memtest 4 MiB x2 passes = 0.12 s; 256 MiB = 7.7 s; stage training <= 0.1 s: 30 s + 0.1 s/MiB
BASE_LIMIT_S = 30
LAND_TRIES = (
    4  # ~half of landings fail on a DHCP timeout (#399); 4 tries = 94 % to land
)
POLL_S = 0.5  # console log is flushed per line; 0.5 s poll vs a result printed within ~0.1 s of the last pass


def run_once(rate: str, mib: int) -> str:
    for _ in range(LAND_TRIES):
        land = subprocess.run(
            [str(REPO / "dev.py"), "uboot-test", "--cold"],
            capture_output=True,
            text=True,
            timeout=LAND_LIMIT_S,
        )
        if not land.returncode:
            break
    else:
        return "NO-RESULT (landing failed)"
    cmd = f"ddrtrain {rate} hold" + (f" mib {mib}" if mib else "")
    limit = BASE_LIMIT_S + mib // 10
    logf = REPO / "tmp" / "logs" / "unvr-console.log"
    start = logf.stat().st_size
    subprocess.run(
        [str(REPO / "dev.py"), "console-send", cmd],
        capture_output=True,
        text=True,
        timeout=30,
    )
    deadline = time.monotonic() + limit
    out = ""
    # the result line is the last the stage prints; stage2_loader = SoC reset (watchdog or hang) = failure
    while time.monotonic() < deadline:
        time.sleep(POLL_S)
        with logf.open("rb") as f:
            f.seek(start)
            out = f.read().decode(errors="replace")
        if re.search(r"RESULT (PASS|FAIL)", out) or "stage2_loader" in out:
            break
    init = re.search(r"al_ddr_init = (-?\d+) in (\d+) us", out)
    res = re.search(r"RESULT (PASS|FAIL)", out)
    errs = re.findall(r"(\d+) errors so far", out)
    if not res:
        return "NO-RESULT (reset)" if "stage2_loader" in out else "NO-RESULT"
    return f"{res.group(1)} init={init.group(1) if init else '?'}/{init.group(2) if init else '?'}us memtest_errors={errs[-1] if errs else '?'}"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("rate", choices=["1866", "2133", "2400"])
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument(
        "--mib", type=int, default=0, help="memtest size, 0 = stage default (4)"
    )
    a = ap.parse_args()
    tally: dict[str, int] = {}
    for i in range(a.runs):
        try:
            r = run_once(a.rate, a.mib)
        except subprocess.TimeoutExpired as e:
            r = f"NO-RESULT (timeout: {e.cmd[1] if len(e.cmd) > 1 else e.cmd})"
        log(f"{a.rate} mib={a.mib or 4} run {i + 1}/{a.runs}: {r}")
        key = r.split()[0]
        tally[key] = tally.get(key, 0) + 1
    log(f"{a.rate} mib={a.mib or 4}: {tally} at {time.strftime('%Y-%m-%dT%H:%M:%S%z')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
