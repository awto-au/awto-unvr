#!/usr/bin/env python3
"""Repeat `tftpboot` on the live U-Boot console and tally speed per run (#408).
Each run also counts sw1 lan5 STP TCN BPDUs (a link bounce upstream shows as one).
Log: tmp/logs/uboot-tftp-loop.log
Usage: scripts/uboot-tftp-loop.py [-n 10] [--pre 'setenv x 1' ...]"""

import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOG = REPO / "tmp/logs/uboot-tftp-loop.log"
SW1 = os.environ.get("UBOOT_LOOP_SW1", "")  # root@<switch>; empty = no TCN count


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def console(text, expect, timeout=30):
    r = sh(
        [
            str(REPO / "dev.py"),
            "console-send",
            "--expect",
            expect,
            "--timeout",
            str(timeout),
            text,
        ],
        cwd=REPO,
    )
    return r.stdout + r.stderr


def tcn_count():
    if not SW1:
        return 0
    r = sh(
        [
            "ssh",
            "-o",
            "BatchMode=yes",
            "-o",
            "ConnectTimeout=5",
            SW1,
            "dmesg | grep -c 'port 4(lan5) received tcn'",
        ]
    )
    try:
        return int(r.stdout.strip())
    except ValueError:
        return -1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=10)
    ap.add_argument("--pre", action="append", default=[])
    ap.add_argument("--stop-on-stall", action="store_true")
    ap.add_argument("--file", default="u-boot-chainload.bin")
    a = ap.parse_args()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    out = LOG.open("a")

    def log(m):
        line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {m}"
        print(line, flush=True)
        out.write(line + "\n")
        out.flush()

    for p in a.pre:
        console(p, "awto-nas#", 6)
        log(f"pre: {p}")
    slow = 0
    for i in range(a.n):
        t0 = tcn_count()
        txt = console(
            f"tftpboot 0x20000000 {a.file}", "Bytes transferred|Retry count|Abort", 30
        )
        t1 = tcn_count()
        m = re.search(r"([\d.]+) (KiB|MiB)/s", txt)
        spd = f"{m.group(1)} {m.group(2)}/s" if m else "NONE"
        bad = (not m) or m.group(2) == "KiB"
        slow += bad
        log(f"run {i + 1}/{a.n}: {spd} tcn+{t1 - t0} {'STALL' if bad else 'ok'}")
        if bad and a.stop_on_stall:
            break
    log(f"summary: {slow} stalls of {a.n}")
    return 1 if slow else 0


if __name__ == "__main__":
    sys.exit(main())
