#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Count kernel panics per clock config: reboot cycles + sustained mixed load (#414).

  ./dev.py stability-ab [--configs '2000/2133;1700/2133'] [--cycles 8] [--load-min 10]

- Per config: set cpu_mhz/ddr_mhz as the saved default, reboot, N reboot cycles, then
  rx4+hdd+usb load runs back to back for --load-min minutes.
- Panics = new 'Kernel panic' lines in tmp/logs/unvr-console.log during the config's window.
- Restores 2000/2133 (the project default) at the end.
- Small counts: the panic rate seen so far is ~1 per hours, so a clean window is weak evidence.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
from _repo import make_log  # noqa: E402

log = make_log("stability-ab")
CONSOLE = ROOT / "tmp" / "logs" / "unvr-console.log"
DEV = [sys.executable, str(ROOT / "dev.py")]
DEFAULT = "2000/2133/4,3"  # docs/improvements-over-stock.md: cpu_mhz=2000 l2_lat=4,3
# One load run = 15 s window + ~5 s ramp + ssh/iperf setup, measured ~25 s.
LOAD_RUN_CAP_S = 60


def dev(*args: str, cap: int = 600) -> int:
    r = subprocess.run(DEV + list(args), capture_output=True, text=True, timeout=cap)
    log(f"dev.py {' '.join(args)} -> rc {r.returncode}")
    return r.returncode


def panics_since(offset: int) -> int:
    if not CONSOLE.exists():
        return 0
    with CONSOLE.open("rb") as fh:
        fh.seek(offset)
        return len(re.findall(rb"Kernel panic - not syncing", fh.read()))


def console_pos() -> int:
    return CONSOLE.stat().st_size if CONSOLE.exists() else 0


def set_config(cfg: str) -> bool:
    """cfg = cpu/ddr[/l2] e.g. 2000/2133/5,5; cpu 1700 and ddr 1866 mean stock."""
    cpu, ddr, *l2 = cfg.split("/")
    cpu_args = ["stock"] if cpu == "1700" else [cpu]
    if l2:
        cpu_args += ["--l2", l2[0]]
    ddr_arg = "stock" if ddr == "1866" else ddr
    rc = dev("boot-next", "cpu", *cpu_args, "--default", cap=120)
    rc |= dev("boot-next", "ddr", ddr_arg, "--default", "--reboot", cap=300)
    return rc == 0


def run_config(cfg: str, cycles: int, load_min: int) -> dict:
    log(f"=== config {cfg} ===")
    t0 = time.monotonic()
    ok = set_config(cfg)
    pos = (
        console_pos()
    )  # after the reboot: a panic of the previous boot is not this config's
    back = dev("reboot-loop", "-n", str(cycles), cap=cycles * 200) == 0
    runs = 0
    load_end = time.monotonic() + load_min * 60
    while time.monotonic() < load_end:
        runs += 1
        dev(
            "overhead-bench",
            "run",
            f"ab-{cfg.replace('/', '-')}-{runs}",
            "net-rx4,hdd,usb",
            cap=LOAD_RUN_CAP_S * 3,
        )
    res = {
        "config": cfg,
        "set_ok": ok,
        "cycles_back": back,
        "load_runs": runs,
        "panics": panics_since(pos),
        "minutes": round((time.monotonic() - t0) / 60, 1),
    }
    log(f"result {res}")
    return res


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--configs", default="2000/2133;1700/2133")
    ap.add_argument("--cycles", type=int, default=8)
    ap.add_argument("--load-min", type=int, default=10)
    a = ap.parse_args()
    results = []
    try:
        for cfg in a.configs.split(";"):
            results.append(run_config(cfg, a.cycles, a.load_min))
    finally:
        log(f"restoring {DEFAULT}")
        set_config(DEFAULT)
    for r in results:
        log(
            f"SUMMARY {r['config']}: {r['panics']} panics in {r['minutes']} min "
            f"({a.cycles} reboot cycles, {r['load_runs']} load runs)"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
