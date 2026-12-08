#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Boot-to-Linux sweep at a DDR rate: land, `boot`, check Linux, tally (#393).

  ./dev.py ddr-boot-sweep 1866|2133|2400 [--runs N] [--limit-s S] [--env KEY=VAL]

- Setup (once): land, set persistent `ddr_mhz` (none for 1866), saveenv. Each run then lands
  with the retrain (`uboot-test --cold`) and sends `boot`.
- Per run: ddrtrain RESULT / DDR rate line, Linux login within --limit-s of `boot`, last console
  line if not, 10G link-down count, dmesg WARN/ERR lines not in NOISE.
- Log: tmp/logs/ddr-boot-sweep-<rate>-<stamp>.log. Env is left clean (ddr keys unset) at the end.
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

log = make_log("ddr-boot-sweep")
DEV = str(REPO / "dev.py")
CONSOLE = REPO / "tmp" / "logs" / "unvr-console.log"
LAND_LIMIT_S = 150  # same bound as ddrtrain-sweep.py
LAND_TRIES = 6  # ~half of landings fail on a DHCP timeout (#399)
POLL_S = 1.0  # console log is flushed per line
SETUP_TRIES = 3  # landing flake (#399) or a console glitch during saveenv
SSH_LIMIT_S = 90  # brief: Linux reachable within 90 s of `boot`
# dmesg lines present on every healthy boot (seen at 1866, 2026-12-08)
NOISE = (
    "supply",
    "VPD",
    "MSI",
    "perfevents",
    "KASLR",
    "Optimal transfer",
    "bpf-restrict-fs",
    "journal",
    "deferred probe",
    "taints kernel",
    "of_irq_parse_pci",
    "non optimal adapter",
    "hctosys",
    "tx_disable",
    "spi-nor",
    "kauditd",
    "Link is Down",
)


def dev(*args: str, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run(
        [DEV, *args], capture_output=True, text=True, errors="replace", timeout=timeout
    )


def land() -> bool:
    for _ in range(LAND_TRIES):
        r = dev("uboot-test", "--cold", timeout=LAND_LIMIT_S)
        if not r.returncode:
            return True
    return False


def console_since(off: int) -> str:
    with CONSOLE.open("rb") as f:
        f.seek(off)
        return f.read().decode(errors="replace")


def set_env(rate: str, extra: list[str] | None = None) -> bool:
    cmd = "setenv bootdelay; setenv ddr_mhz_once; setenv ddr_attempt; setenv ddr_ch1_div; "
    cmd += "".join(f"setenv {kv.replace('=', ' ', 1)}; " for kv in extra or [])
    cmd += f"setenv ddr_mhz {rate}; " if rate != "1866" else "setenv ddr_mhz; "
    # saveenv erases + writes SPI flash: ~8 s measured (2026-12-08); 30 s = stall bound
    r = dev("console-send", "--expect", "OK", "--timeout", "30", cmd + "saveenv")
    return not r.returncode


def one_run(limit_s: int) -> dict:
    res: dict = {}
    off = CONSOLE.stat().st_size
    if not land():
        return {"landed": False}
    res["landed"] = True
    mid = CONSOLE.stat().st_size
    pre = console_since(off)
    res["rate"] = (re.findall(r"ddrtrain: DDR (\d+) MT/s", pre) or ["?"])[-1]
    res["result"] = (re.findall(r"RESULT (PASS|FAIL)", pre) or ["-"])[-1]
    res["skipped"] = "did not complete" in pre
    dev("console-send", "boot")
    t0 = time.monotonic()
    up = False
    while time.monotonic() - t0 < limit_s:
        time.sleep(POLL_S)
        if "woomera login" in console_since(mid):
            up = True
            break
    res["login_s"] = round(time.monotonic() - t0, 1) if up else None
    if not up:
        last = [x for x in console_since(mid).splitlines() if x.strip()]
        res["last"] = last[-1][:120] if last else ""
        return res
    r = dev(
        "ssh",
        "--",
        "dmesg | grep -c 'enp0s2: Link is Down'; dmesg -l warn,err",
        timeout=120,
    )
    lines = [
        x for x in r.stdout.splitlines() if x.startswith("[") or x.strip().isdigit()
    ]
    res["link_down"] = int(lines[0]) if lines and lines[0].strip().isdigit() else None
    res["new"] = [
        re.sub(r"^\[\s*[\d.]+\]\s*", "", x)[:100]
        for x in lines[1:]
        if not any(n in x for n in NOISE)
    ]
    return res


def reboot_run(rate: str, limit_s: int) -> dict:
    """Real path: ssh reboot, awto-uboot (flashed) retrains from the saved env, Linux login."""
    res: dict = {}
    off = CONSOLE.stat().st_size
    dev("ssh", "--", "reboot", timeout=60)
    t0 = time.monotonic()
    while time.monotonic() - t0 < limit_s:
        time.sleep(POLL_S)
        if "woomera login" in console_since(off):
            res["login_s"] = round(time.monotonic() - t0, 1)
            break
    pre = console_since(off)
    res["rate"] = (re.findall(r"ddrtrain: DDR (\d+) MT/s", pre) or ["1866"])[-1]
    res["result"] = (re.findall(r"RESULT (PASS|FAIL)", pre) or ["-"])[-1]
    if "login_s" not in res:
        res["last"] = ([x for x in pre.splitlines() if x.strip()] or [""])[-1][:120]
        dev("power-cycle", timeout=120)
        return res
    time.sleep(10.0)  # sshd comes up a few s after the login prompt
    r = dev(
        "ssh",
        "--",
        "dmesg | grep -c 'enp0s2: Link is Down'; dmesg -l warn,err",
        timeout=120,
    )
    lines = [
        x for x in r.stdout.splitlines() if x.startswith("[") or x.strip().isdigit()
    ]
    res["link_down"] = int(lines[0]) if lines and lines[0].strip().isdigit() else None
    res["new"] = [
        re.sub(r"^\[\s*[\d.]+\]\s*", "", x)[:100]
        for x in lines[1:]
        if not any(n in x for n in NOISE)
    ]
    return res


def main_reboot(a: argparse.Namespace) -> int:
    dev("boot-next", "ddr", "stock" if a.rate == "1866" else a.rate, "--default")
    n = {"ok": 0, "nologin": 0, "wrongrate": 0, "linkdown": 0, "newlines": 0}
    for i in range(a.runs):
        r = reboot_run(a.rate, a.limit_s)
        log(f"{a.rate} reboot {i + 1}/{a.runs}: {r}")
        if r.get("login_s") is None:
            n["nologin"] += 1
            continue
        n["ok"] += 1
        n["wrongrate"] += r["rate"] != a.rate
        n["linkdown"] += bool(r.get("link_down"))
        n["newlines"] += bool(r.get("new"))
    log(
        f"{a.rate} reboot sweep: {n} of {a.runs} at {time.strftime('%Y-%m-%dT%H:%M:%S%z')}"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("rate", choices=["1866", "2133", "2400"])
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--limit-s", type=int, default=SSH_LIMIT_S)
    ap.add_argument(
        "--env", action="append", default=[], help="extra KEY=VAL set before the runs"
    )
    ap.add_argument(
        "--reboot",
        action="store_true",
        help="real path: ssh reboot, flashed awto-uboot",
    )
    a = ap.parse_args()
    if a.reboot:
        return main_reboot(a)
    for _ in range(SETUP_TRIES):
        if land() and set_env(a.rate, a.env):
            break
    else:
        log("setup failed (landing or saveenv)")
        return 1
    n = {"ok": 0, "nologin": 0, "nolanding": 0, "linkdown": 0, "newlines": 0}
    for i in range(a.runs):
        r = one_run(a.limit_s)
        log(f"{a.rate} run {i + 1}/{a.runs}: {r}")
        if not r.get("landed"):
            n["nolanding"] += 1
        elif r.get("login_s") is None:
            n["nologin"] += 1
        else:
            n["ok"] += 1
            n["linkdown"] += bool(r.get("link_down"))
            n["newlines"] += bool(r.get("new"))
    set_env("1866")
    log(f"{a.rate}: {n} of {a.runs} at {time.strftime('%Y-%m-%dT%H:%M:%S%z')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
