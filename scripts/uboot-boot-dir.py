#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Catch awto-nas# on the next boot and boot a /boot/awto/<dir> profile from the USB SSD (#414).

  ./dev.py uboot-boot-dir usb-perf [--cpu 1700] [--wait 900]

- Recovery when the saved profile's kernel panics before ssh is up: no Linux, no relay.
- Waits on the console socket for our U-Boot banner (someone power-cycles the box), stops
  autoboot, optionally `cpupll set <MHz>`, then loads uEnv.txt/uImage/unvr.dtb/initrd from <dir>.
- Same load sequence as CONFIG_BOOTCOMMAND's profile branch.
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import _console as con  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("uboot-boot-dir")
BANNER = "U-Boot 2026"
# CONFIG_BOOTDELAY=2: the countdown is 2 s; a key every 50 ms lands well inside it.
KEY_PERIOD_S = 0.05
# Banner -> autoboot prompt: board init + DDR retrain + env load, observed ~6-10 s; 20 s = 2x.
PROMPT_CAP_S = 20


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dir")
    ap.add_argument("--cpu", type=int)
    ap.add_argument("--wait", type=int, default=900, help="s to wait for a power cycle")
    a = ap.parse_args()
    s = con.connect()
    log(f"waiting up to {a.wait} s for '{BANNER}' (power-cycle the box now)")
    # awto-uboot prints its banner twice (SRAM stage, then main): stop at the second.
    seen = 0
    end = time.monotonic() + a.wait
    buf = b""
    while seen < 2 and time.monotonic() < end:
        _, hit = con._ru(s, BANNER, 1)
        if hit:
            seen += 1
            log(f"banner {seen}")
    if seen < 2:
        log("no U-Boot banner seen: box not power-cycled or console dead")
        return 2
    end = time.monotonic() + PROMPT_CAP_S
    while time.monotonic() < end:
        s.sendall(b" ")
        try:
            buf += s.recv(4096)
        except TimeoutError:
            pass
        if con.AWTO_PROMPT.encode() in buf:
            break
        time.sleep(KEY_PERIOD_S)
    else:
        log(f"no {con.AWTO_PROMPT} within {PROMPT_CAP_S} s")
        return 3
    log("at awto-nas#")
    p = f"/boot/awto/{a.dir}"
    cmds = []
    if a.cpu:
        cmds.append(f"cpupll set {a.cpu}")
    cmds.append(
        "usb start; for d in 0 1 2 3; do "
        f"if ext4load usb ${{d}}:2 0x0f000000 {p}/uEnv.txt && "
        "env import -t 0x0f000000 ${filesize} bootargs_alt && "
        f"ext4load usb ${{d}}:2 0x02000000 {p}/uImage && "
        f"ext4load usb ${{d}}:2 0x1a000000 {p}/unvr.dtb && "
        f"ext4load usb ${{d}}:2 0x20000000 {p}/initrd; then "
        "setenv bootargs ${bootargs_alt}; "
        "bootm 0x02000000 0x20000000:${filesize} 0x1a000000; fi; done"
    )
    for c in cmds:
        s.sendall(c.encode() + b"\r")
        log(f"sent: {c[:100]}")
    out, hit = con._ru(s, "Starting kernel", 60, extra=("Unknown command", "## Error"))
    log(f"result: {hit}; tail: {out[-400:].decode(errors='replace')!r}")
    return 0 if hit == "Starting kernel" else 4


if __name__ == "__main__":
    sys.exit(main())
