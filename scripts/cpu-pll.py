#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Runtime CPU PLL reprogram (overclock) for woomera's AL-324 (#29). Runs on the box over ssh.

  ./dev.py cpu-pll status              # decode the CPU PLL (read-only)
  ./dev.py cpu-pll set MHZ             # plan only: old -> new register values
  ./dev.py cpu-pll set MHZ --go        # program -> relock (vendor sequence)
  ./dev.py cpu-pll install MHZ         # boot timer: apply MHZ 120 s after every boot (and now)
  ./dev.py cpu-pll uninstall           # remove the boot timer (stock 1700 from the next boot)
  ./dev.py cpu-pll bench               # one-core stress-ng int64 bogo ops/s (scales with core clock)

- PLL is REV1 (status_7 revision 0). Values come from the vendor HAL's al_pll_freq_map_v1_100 only.
- Sequence = vendor al_pll_freq_set_v1 (live relock). --bypass wraps it in PLL bypass (left the cores slow, #29)
  On lock timeout the previous values are restored.
- Runtime only: a cold power cycle returns the strap's 1700 MHz. Findings: issue #29.
"""

from __future__ import annotations

import mmap
import os
import re
import struct
import subprocess
import sys
import time
from pathlib import Path

RING = 0xFD860000
CPU = 0xD00  # CPU PLL block inside the ring page
SETUP_0, SETUP_1, SETUP_6, STATUS_7 = 0x00, 0x04, 0x18, 0x1C
RELOCK = BYPASS = LOCK = 1 << 31
# MHz -> (nf, nr, od, bwadj), copied from the vendor al_pll_freq_map_v1_100 (REV1, 100 MHz ref).
V1_100 = {
    1600: (31, 0, 1, 15),
    1700: (33, 0, 1, 16),
    1800: (35, 0, 1, 17),
    1900: (37, 0, 1, 18),
    2000: (19, 0, 0, 9),
    2100: (20, 0, 0, 9),
    2200: (21, 0, 0, 10),
    2300: (22, 0, 0, 10),
    2400: (23, 0, 0, 11),
    2500: (24, 0, 0, 11),
    2600: (25, 0, 0, 12),
    2700: (26, 0, 0, 12),
}
# PLL relock has no documented bound; generic PLLs lock in tens to hundreds of us. 2 ms then restore + log
# the measured time, so a too-short limit names itself instead of hanging (rule: aggressive timeouts).
LOCK_TIMEOUT_S = 0.002


class Pll:
    def __init__(self, write: bool) -> None:
        flags = os.O_RDWR if write else os.O_RDONLY
        self.fd = os.open("/dev/mem", flags | os.O_SYNC)
        prot = mmap.PROT_READ | (mmap.PROT_WRITE if write else 0)
        self.m = mmap.mmap(self.fd, 0x1000, mmap.MAP_SHARED, prot, offset=RING)

    def rd(self, reg: int) -> int:
        return struct.unpack("<I", self.m[CPU + reg : CPU + reg + 4])[0]

    def wr(self, reg: int, val: int) -> None:
        self.m[CPU + reg : CPU + reg + 4] = struct.pack("<I", val & 0xFFFFFFFF)

    def wait_lock(self) -> float | None:
        t0 = time.monotonic()
        while time.monotonic() - t0 < LOCK_TIMEOUT_S:
            if self.rd(STATUS_7) & LOCK:
                return time.monotonic() - t0
        return None


def decode(s0: int, s1: int) -> dict:
    nf, nr, od = s0 & 0x1FFF, (s0 >> 16) & 0x3F, (s0 >> 24) & 0xF
    return {
        "nf": nf,
        "nr": nr,
        "od": od,
        "bwadj": s1 & 0xFFF,
        "mhz": round(100 * (nf + 1) / ((nr + 1) * (od + 1)), 2),
    }


def setup0_for(mhz: int) -> tuple[int, int]:
    nf, nr, od, bw = V1_100[mhz]
    return (nf | nr << 16 | od << 24), bw


def status() -> int:
    p = Pll(write=False)
    s0, s1, s6, st = (p.rd(r) for r in (SETUP_0, SETUP_1, SETUP_6, STATUS_7))
    rev = (st >> 16) & 0xF
    print(
        f"setup_0=0x{s0:08x} setup_1=0x{s1:08x} setup_6=0x{s6:08x} status_7=0x{st:08x} "
        f"rev={rev} locked={bool(st & LOCK)} bypass={bool(s6 & BYPASS)} {decode(s0, s1)}"
    )
    return 0 if rev == 0 else 3


def set_freq(mhz: int, go: bool, bypass: bool = False) -> int:
    if mhz not in V1_100:
        print(f"refused: {mhz} MHz not in the vendor v1 table {sorted(V1_100)}")
        return 2
    p = Pll(write=go)
    if (p.rd(STATUS_7) >> 16) & 0xF:
        print("refused: PLL revision is not REV1")
        return 3
    old0, old1, old6 = p.rd(SETUP_0), p.rd(SETUP_1), p.rd(SETUP_6)
    new0, bw = setup0_for(mhz)
    new1 = (old1 & ~0xFFF) | bw
    print(
        f"plan: setup_0 0x{old0:08x} -> 0x{new0:08x}, setup_1 0x{old1:08x} -> 0x{new1:08x}"
    )
    print(f"      {decode(old0, old1)} -> {decode(new0, new1)}")
    if not go:
        print("plan only; pass --go to write")
        return 0
    # Vendor al_pll_freq_set_v1 clears bypass and relocks live. --bypass wraps it: on 2026-12-02 that left the
    # cores ~19x slow even after returning to 1700 MHz (#29), so it is opt-in only.
    p.wr(SETUP_6, (old6 | BYPASS) if bypass else (old6 & ~BYPASS))
    p.wr(SETUP_0, new0)
    p.wr(SETUP_1, new1)
    p.wr(SETUP_0, new0 | RELOCK)
    t = p.wait_lock()
    if t is None:
        print(
            f"LOCK TIMEOUT after {LOCK_TIMEOUT_S * 1e3:.1f} ms at {mhz} MHz; restoring previous values"
        )
        p.wr(SETUP_0, old0 & ~RELOCK)
        p.wr(SETUP_1, old1)
        p.wr(SETUP_0, old0 | RELOCK)
        t2 = p.wait_lock()
        if t2 is None:
            print(
                "restore did not lock either: leaving BYPASS on (cores on the 100 MHz reference)"
            )
            return 4
        p.wr(SETUP_6, old6 & ~BYPASS)
        print(f"restored, relocked in {t2 * 1e6:.0f} us")
        return 5
    p.wr(SETUP_6, old6 & ~BYPASS)
    print(f"locked in {t * 1e6:.0f} us; bypass off")
    return status()


def bench() -> int:
    """stress-ng one core, int64 method: register-only arithmetic, so bogo ops/s scales with the core clock."""
    r = subprocess.run(
        [
            "stress-ng",
            "--cpu",
            "1",
            "--cpu-method",
            "int64",
            "--timeout",
            "5s",
            "--metrics-brief",
        ],
        capture_output=True,
        text=True,
        timeout=30,  # 5 s run + start-up; expiry raises and the caller sees the traceback
    )
    out = r.stdout + r.stderr  # stress-ng's metrics line goes to either, by version
    m = re.search(r"\]\s+cpu\s+\d+\s+[\d.]+\s+[\d.]+\s+[\d.]+\s+([\d.]+)", out)
    print(f"int64 1 core: {m.group(1) if m else '?'} bogo ops/s (real time)")
    return 0 if m else 1


def box_main(argv: list[str]) -> int:
    if argv[:1] == ["status"]:
        return status()
    if argv[:1] == ["bench"]:
        return bench()
    if argv[:1] == ["set"] and len(argv) >= 2:
        return set_freq(int(argv[1]), "--go" in argv, "--bypass" in argv)
    print(__doc__)
    return 2


BOX_COPY = "/usr/local/sbin/awto-cpu-pll.py"
UNIT = "awto-cpu-mhz"
# Applied 120 s after boot, so a clock that fails at boot leaves time to ssh in and `uninstall`.
UNIT_TEXT = """[Unit]
Description=awto CPU clock {mhz} MHz via runtime PLL relock (#29)

[Service]
Type=oneshot
ExecStart=/usr/bin/python3 {copy} --local set {mhz} --go
"""
TIMER_TEXT = """[Unit]
Description=apply the awto CPU clock 120 s after boot (#29)

[Timer]
OnBootSec=120

[Install]
WantedBy=timers.target
"""


def install(host: str, mhz: int) -> int:
    """Copy the tool to the box and enable the boot timer; applies the clock now as well."""
    if mhz not in V1_100:
        print(f"refused: {mhz} MHz not in {sorted(V1_100)}")
        return 2
    d = "/etc/systemd/system"
    for path, text in (
        (f"{d}/{UNIT}.service", UNIT_TEXT.format(mhz=mhz, copy=BOX_COPY)),
        (f"{d}/{UNIT}.timer", TIMER_TEXT),
    ):
        subprocess.run(
            ["ssh", host, f"cat > {path}"],
            input=text,
            text=True,
            check=True,
            timeout=30,
        )
    r = subprocess.run(
        [
            "ssh",
            host,
            f"install -m 755 /root/cpu-pll.py {BOX_COPY} && systemctl daemon-reload && "
            f"systemctl enable --now {UNIT}.timer && systemctl start {UNIT}.service && "
            f"systemctl is-enabled {UNIT}.timer && python3 {BOX_COPY} --local status",
        ],
        text=True,
        timeout=60,  # copy + daemon-reload + one relock: a few seconds; expiry = box hung, see #29
    )
    return r.returncode


def uninstall(host: str) -> int:
    return subprocess.run(
        [
            "ssh",
            host,
            f"systemctl disable --now {UNIT}.timer; rm -f /etc/systemd/system/{UNIT}.service "
            f"/etc/systemd/system/{UNIT}.timer {BOX_COPY}; systemctl daemon-reload; echo removed",
        ],
        text=True,
        timeout=30,  # three file removals and a reload
    ).returncode


def main() -> int:
    argv = sys.argv[1:]
    if "--local" in argv:
        argv.remove("--local")
        return box_main(argv)
    here = Path(__file__).resolve().parent
    sys.path.insert(0, str(here))
    from _net import WOOMERA_DATA_IP
    from _repo import make_log

    log = make_log("cpu-pll")
    subprocess.run(
        [
            "scp",
            "-q",
            str(Path(__file__).resolve()),
            f"root@{WOOMERA_DATA_IP}:/root/cpu-pll.py",
        ],
        check=True,
    )
    if argv[:1] == ["install"] and len(argv) == 2:
        return install(f"root@{WOOMERA_DATA_IP}", int(argv[1]))
    if argv[:1] == ["uninstall"]:
        return uninstall(f"root@{WOOMERA_DATA_IP}")
    r = subprocess.run(
        [
            "ssh",
            f"root@{WOOMERA_DATA_IP}",
            "python3 /root/cpu-pll.py --local " + " ".join(argv),
        ],
        capture_output=True,
        text=True,
        timeout=60,  # status/set finish in under a second, bench in ~4 s; a hung box shows as expiry
    )
    out = (r.stdout + r.stderr).rstrip()
    log(
        f"cpu-pll {' '.join(argv)} rc={r.returncode}\n{out}"
    )  # make_log also echoes to the terminal
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
