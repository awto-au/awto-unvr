#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Count kernel panics per clock config: reboot cycles + sustained mixed load (#414).

  ./dev.py stability-ab [--configs '2000/2133;1700/2133'] [--cycles 8] [--load-min 10]

- Per config: set cpu_mhz/ddr_mhz as the saved default, reboot, N reboot cycles, then
  rx4+hdd+usb load runs back to back for --load-min minutes.
- Panics = new 'Kernel panic' lines in tmp/logs/unvr-console.log during the config's window.
- Config `as-is`: load the box as it stands (no set, reboot or restore).
- A panic is counted and waited out; non-panic failures (link drop) are waited out, MAX_FAULTS in a row aborts.
- Restores DEFAULT at the end when any config was set.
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


# awto-uboot cpu_mhz allowed values (uboot-port/board/annapurna/alpine/al_cpupll.c).
CPU_OK = (1600, 1700, 1800, 1900, 2000, 2100, 2200, 2300, 2400, 2500, 2600, 2700)
# wait-for-boot own default is 300 s (1.5x slowest observed boot).
WAIT_CAP_S = 330
# --configs as-is: load the box as it stands, no set/reboot/restore (e.g. a cmdline change under test).
AS_IS = "as-is"
# Non-panic failures in a row before an arm gives up: each waits up to WAIT_CAP_S, so 6 ~ a 30 min outage.
MAX_FAULTS = 6
# ssh-woomera on an up box: MAC resolve + one round trip, ~3 s; 15 s also covers a /24 rescan.
SSH_UP_CAP_S = 15


def validate(cfg: str) -> None:
    cpu, ddr, *l2 = cfg.split("/")
    if int(cpu) not in CPU_OK:
        sys.exit(f"config {cfg}: cpu {cpu} not in {CPU_OK}")
    if l2 and not re.fullmatch(r"[2-8],[2-5]", l2[0]):
        sys.exit(f"config {cfg}: l2 '{l2[0]}' must be D,T")


def applied(cfg: str, pos: int) -> bool:
    """The boot after set_config really ran cfg: read awto-uboot's cpupll lines."""
    cpu, _ddr, *l2 = cfg.split("/")
    with CONSOLE.open("rb") as fh:
        fh.seek(pos)
        txt = fh.read().decode(errors="replace")
    if int(cpu) != 1700 and f"-> {cpu} MHz" not in txt:
        return False
    if int(cpu) == 1700 and "MHz, lock" in txt:
        return False
    if l2:
        d, t = l2[0].split(",")
        return "now L2CTLR" in txt and f"data {d}+0 tag {t}+0" in txt
    return True


def dev(*args: str, cap: int = 600) -> int:
    r = subprocess.run(DEV + list(args), capture_output=True, text=True, timeout=cap)
    log(f"dev.py {' '.join(args)} -> rc {r.returncode}")
    if r.returncode:  # the reason, not just the rc
        for ln in (r.stdout + r.stderr).strip().splitlines()[-4:]:
            log(f"  | {ln}")
    return r.returncode


def wait_up() -> int:
    """wait-for-boot only watches for a NEW login prompt, so it blocks its full cap on a box already up."""
    if dev("ssh", "--", "true", cap=SSH_UP_CAP_S) == 0:
        return 0
    return dev("wait-for-boot", cap=WAIT_CAP_S)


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
    wait_up()
    cpu, ddr, *l2 = cfg.split("/")
    cpu_args = ["stock"] if cpu == "1700" else [cpu]
    if l2:
        cpu_args += ["--l2", l2[0]]
    ddr_arg = "stock" if ddr == "1866" else ddr
    rc = dev("boot-next", "cpu", *cpu_args, "--default", cap=120)
    rc |= dev("boot-next", "ddr", ddr_arg, "--default", "--reboot", cap=300)
    return rc == 0


def run_config(cfg: str, cycles: int, load_min: int, allow: list[str]) -> dict:
    log(f"=== config {cfg} ===")
    t0 = time.monotonic()
    pos = console_pos()
    if cfg == AS_IS:
        return load_phase(cfg, t0, pos, load_min, allow, back=True)
    ok = set_config(cfg)
    if not ok:
        log("set_config failed, retrying once")
        ok = set_config(cfg)
    wait_up()
    verified = ok and applied(cfg, pos)
    pos = console_pos()  # panics of the previous boot are not this config's
    if not verified:
        res = {
            "config": cfg,
            "verified": False,
            "note": "config did not apply, arm skipped",
        }
        log(f"result {res}")
        return res
    back = cycles == 0 or dev("reboot-loop", "-n", str(cycles), cap=cycles * 200) == 0
    return load_phase(cfg, t0, console_pos(), load_min, allow, back)


def load_phase(
    cfg: str, t0: float, pos: int, load_min: int, allow: list[str], back: bool
) -> dict:
    """Load until load_min is up; a panic is counted and waited out, a network drop is waited out."""
    runs = failed = panics_seen = faults = 0
    load_end = time.monotonic() + load_min * 60
    while time.monotonic() < load_end:
        runs += 1
        rc = dev(
            "overhead-bench",
            "run",
            f"ab-{cfg.replace('/', '-')}-{runs}",
            "net-rx4,hdd,usb",
            *[a for ip in allow for a in ("--allow-client", ip)],
            cap=LOAD_RUN_CAP_S * 3,
        )
        if rc == 0:
            faults = 0
            continue
        failed += 1
        if panics_since(pos) == panics_seen:  # no panic: link drop or tool fault
            faults += 1
            if faults >= MAX_FAULTS:
                log(f"{faults} load runs in a row failed without a panic - aborting")
                break
        panics_seen = panics_since(pos)
        while (
            wait_up() != 0
        ):  # a switch flap leaves an up box unreachable; wait_up is ~5 min
            faults += 1
            if faults >= MAX_FAULTS:
                break
        if faults >= MAX_FAULTS:
            log(f"box unreachable through {faults} waits - aborting")
            break
    res = {
        "config": cfg,
        "verified": True,
        "cycles_back": back,
        "load_runs_ok": runs - failed,
        "load_runs_failed": failed,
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
    ap.add_argument(
        "--allow-client",
        action="append",
        default=[],
        help="NFS/SMB client IP passed to overhead-bench",
    )
    a = ap.parse_args()
    results = []
    cfgs = a.configs.split(";")
    for cfg in cfgs:
        if cfg != AS_IS:
            validate(cfg)
    try:
        for cfg in cfgs:
            results.append(run_config(cfg, a.cycles, a.load_min, a.allow_client))
    finally:
        if any(c != AS_IS for c in cfgs):
            log(f"restoring {DEFAULT}")
            set_config(DEFAULT)
    for r in results:
        if not r["verified"]:
            log(f"SUMMARY {r['config']}: NOT APPLIED, no result")
            continue
        log(
            f"SUMMARY {r['config']}: {r['panics']} panics in {r['minutes']} min "
            f"({r['load_runs_ok']} load runs ok, {r['load_runs_failed']} failed)"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
