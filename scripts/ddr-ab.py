#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""A/B memory bandwidth across DDR configs, one reboot per sample (#393).

  ./dev.py ddr-ab CFG [CFG ...] [--rounds N]     CFG = stock | 1866 | 2133 | 2400

- Per sample: land (`uboot-test --cold`), `ddrtrain RATE resume` (not for stock),
  `cpupll set 2000`, `boot`, wait for Linux, `clock-bench --mem LABEL`.
- CFGs are interleaved per round so drift hits every config equally.
- Rows go to bench-history/clock-bench.jsonl, label ab-<cfg>-<round>.
- Log: tmp/logs/ddr-ab.log.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _repo import REPO, make_log  # noqa: E402

log = make_log("ddr-ab")
DEV = str(REPO / "dev.py")
CONSOLE = REPO / "tmp" / "logs" / "unvr-console.log"
LAND_LIMIT_S = 150  # same bound as ddr-boot-sweep.py
LAND_TRIES = 6  # ~half of landings fail on a DHCP timeout (#399)
BOOT_LIMIT_S = 90  # Linux login after `boot`, as ddr-boot-sweep.py
CPU_MHZ = "2000"  # saved cpu_mhz of the normal boot


def dev(*a: str, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run(
        [DEV, *a], capture_output=True, text=True, errors="replace", timeout=timeout
    )


def land() -> bool:
    return any(
        not dev("uboot-test", "--cold", timeout=LAND_LIMIT_S).returncode
        for _ in range(LAND_TRIES)
    )


def sample(cfg: str, label: str) -> bool:
    if not land():
        log(f"{label}: landing failed")
        return False
    if cfg != "stock":
        # stage retrain 3 s + payload unpack 1.4 s; "entering" = pass 2 started
        r = dev("console-send", "--expect", "entering", "--timeout", "25",
                f"ddrtrain {cfg} resume")  # fmt: skip
        if r.returncode:
            log(f"{label}: ddrtrain {cfg} failed")
            return False
    # after a retrain pass 2 needs ~5 s to reach its prompt; early input is lost, so retry
    for _ in range(6):
        r = dev(
            "console-send",
            "--expect",
            f"-> {CPU_MHZ} MHz",
            "--timeout",
            "10",
            f"cpupll set {CPU_MHZ}",
        )
        if not r.returncode:
            break
    else:
        log(f"{label}: cpupll set never applied")
        return False
    mid = CONSOLE.stat().st_size
    dev("console-send", "setenv bootdefault usb; run bootcmd")
    t0 = time.monotonic()
    while time.monotonic() - t0 < BOOT_LIMIT_S:
        time.sleep(1.0)  # console log is flushed per line
        with CONSOLE.open("rb") as f:
            f.seek(mid)
            if b"woomera login" in f.read():
                break
    else:
        log(f"{label}: no login in {BOOT_LIMIT_S} s")
        return False
    for _ in range(30):  # sshd starts a few s after the login prompt
        if not dev("ssh", "--", "true", timeout=30).returncode:
            break
        time.sleep(2.0)
    r = dev("clock-bench", "--mem", label, timeout=170)
    log(f"{label}: {r.stdout.strip()[-300:] or r.stderr.strip()[-300:]}")
    return not r.returncode


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("cfgs", nargs="+", choices=["stock", "1866", "2133", "2400"])
    ap.add_argument("--rounds", type=int, default=3)
    a = ap.parse_args()
    bad = 0
    for rnd in range(1, a.rounds + 1):
        for cfg in a.cfgs:
            bad += not sample(cfg, f"ab-{cfg}-{rnd}")
    log(f"done, {bad} failed samples")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
