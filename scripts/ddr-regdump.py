#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Dump the DDR controller / PHY / NB registers at awto-nas# and diff two dumps (#393).

  ./dev.py ddr-regdump dump LABEL     # land (uboot-test --cold), md.l the ranges -> tmp/ddr-regs-LABEL.txt
  ./dev.py ddr-regdump diff A B       # words that differ, with the HAL register name when known

- Run `dump` once with no ddr key (1866) and once with ddr_mhz_once=2133 (./dev.py boot-next ddr 2133 once).
- Ranges: DDRC 0xf0080000 (8 KiB), PUB/PHY 0xf0088000 (8 KiB), NB regs 0xf0070000 (4 KiB), NB PLL 0xfd860c00.
"""

from __future__ import annotations

import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _repo import REPO, make_log  # noqa: E402

log = make_log("ddr-regdump")
DEV = str(REPO / "dev.py")
CONSOLE = REPO / "tmp" / "logs" / "unvr-console.log"
RANGES = [
    (0xF0080000, 0x800),
    (0xF0088000, 0x800),
    (0xF0070000, 0x400),
    (0xFD860C00, 0x20),
]
LAND_TRIES = 6  # DHCP flake (#399)
LAND_LIMIT_S = 150
# md.l 0x800 words = 512 lines of ~52 chars at 115200 baud = ~2.3 s; 15 s = 6x for console jitter
MD_LIMIT_S = 15


def dev(*a: str, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run([DEV, *a], capture_output=True, text=True, timeout=timeout)


def dump(label: str) -> int:
    for _ in range(LAND_TRIES):
        if not dev("uboot-test", "--cold", timeout=LAND_LIMIT_S).returncode:
            break
    else:
        log("landing failed")
        return 1
    words: dict[int, int] = {}
    for base, n in RANGES:
        off = CONSOLE.stat().st_size
        # the typed command echoes "${m}END"; only the executed echo prints "DDREND"
        dev(
            "console-send", "--expect", "DDREND", "--timeout", str(MD_LIMIT_S),
            f"setenv m DDR; md.l 0x{base:x} 0x{n:x}; echo ${{m}}END",
        )  # fmt: skip
        time.sleep(1)  # last echo lines flush
        txt = CONSOLE.open("rb")
        txt.seek(off)
        for line in txt.read().decode(errors="replace").splitlines():
            m = re.match(
                r"(?:\[[\d:.]+\]\s*)?([0-9a-f]{8}): ((?:[0-9a-f]{8} ?){1,4})", line
            )
            if m:
                a = int(m.group(1), 16)
                for i, w in enumerate(m.group(2).split()):
                    words[a + 4 * i] = int(w, 16)
        log(
            f"{base:#x}+{n:#x}: {len([a for a in words if base <= a < base + 4 * n])} words"
        )
    out = REPO / "tmp" / f"ddr-regs-{label}.txt"
    out.write_text("".join(f"{a:08x} {w:08x}\n" for a, w in sorted(words.items())))
    log(f"wrote {out} ({len(words)} words)")
    return 0


def load(label: str) -> dict[int, int]:
    p = REPO / "tmp" / f"ddr-regs-{label}.txt"
    return {
        int(x.split()[0], 16): int(x.split()[1], 16) for x in p.read_text().splitlines()
    }


def diff(a: str, b: str) -> int:
    da, db = load(a), load(b)
    n = 0
    for addr in sorted(set(da) | set(db)):
        if da.get(addr) != db.get(addr):
            n += 1
            va, vb = da.get(addr), db.get(addr)
            print(
                f"{addr:08x}  {a}={va if va is None else f'{va:08x}'}  {b}={vb if vb is None else f'{vb:08x}'}"
            )
    print(f"{n} words differ of {len(set(da) | set(db))}")
    return 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "dump":
        sys.exit(dump(sys.argv[2]))
    if len(sys.argv) == 4 and sys.argv[1] == "diff":
        sys.exit(diff(sys.argv[2], sys.argv[3]))
    sys.exit(__doc__)
