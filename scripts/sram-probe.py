#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Probe the AL-324 on-chip SRAM regions from Linux via /dev/mem (#393 SRAM DDR-retrain stage).

  ./dev.py sram-probe ll        # LL SRAM 0xf2000000, 256 KiB
  ./dev.py sram-probe eth       # eth SRAM units 0xf2200000 / 0xf2280000, 416 KiB each
  ./dev.py sram-probe eth-gap   # the 96 KiB gaps after each unit (not known to exist)

- Per 4 KiB block: 32-bit read, write a pattern, read back, restore. First and last word of each block.
- Regions are unclaimed in /proc/iomem (checked before probing; refuses if claimed).
- An unanswered region hangs the box (needs a power cycle): `eth` did, 2026-12-02 (#393). One region per run.
"""

from __future__ import annotations

import ctypes
import mmap
import os
import subprocess
import sys
from pathlib import Path

BLOCK = 0x1000
REGIONS = {
    "ll": [(0xF2000000, 0x40000)],
    "eth": [(0xF2200000, 0x68000), (0xF2280000, 0x68000)],
    "eth-gap": [(0xF2268000, 0x18000), (0xF22E8000, 0x18000)],
}


def claimed(base: int, size: int) -> list[str]:
    hits = []
    for line in Path("/proc/iomem").read_text().splitlines():
        rng = line.split(":")[0].strip()
        lo, hi = (int(x, 16) for x in rng.split("-"))
        if lo < base + size and hi >= base and lo != 0:
            hits.append(line.strip())
    return hits


def probe(base: int, size: int) -> tuple[int, list[str]]:
    fd = os.open("/dev/mem", os.O_RDWR | os.O_SYNC)
    m = mmap.mmap(
        fd, size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=base
    )
    bad = []
    ok = 0
    for off in range(0, size, BLOCK):
        for w in (off, off + BLOCK - 4):
            cell = ctypes.c_uint32.from_buffer(m, w)
            old = cell.value
            pat = ((base + w) ^ 0xA5A5A5A5) & 0xFFFFFFFF
            cell.value = pat
            got = cell.value
            cell.value = old
            if got == pat and cell.value == old:
                ok += 1
            else:
                bad.append(f"0x{base + w:08x}: wrote 0x{pat:08x} read 0x{got:08x}")
            del cell
    m.close()
    os.close(fd)
    return ok, bad


def box_main(region: str) -> int:
    rc = 0
    for base, size in REGIONS[region]:
        hits = claimed(base, size)
        if hits:
            print(f"0x{base:08x}+0x{size:x}: REFUSED, claimed in /proc/iomem: {hits}")
            rc = 2
            continue
        print(f"0x{base:08x}+0x{size:x}: probing {size // BLOCK} blocks", flush=True)
        ok, bad = probe(base, size)
        print(f"  {ok} words OK, {len(bad)} bad")
        for b in bad[:20]:
            print(f"  BAD {b}")
        rc = rc or (1 if bad else 0)
    return rc


def main() -> int:
    argv = sys.argv[1:]
    if "--local" in argv:
        argv.remove("--local")
        return box_main(argv[0])
    if len(argv) != 1 or argv[0] not in REGIONS:
        sys.exit(f"usage: sram-probe {{{'|'.join(REGIONS)}}}")
    here = Path(__file__).resolve().parent
    sys.path.insert(0, str(here))
    from _net import WOOMERA_DATA_IP
    from _repo import make_log

    log = make_log("sram-probe")
    host = f"root@{WOOMERA_DATA_IP}"
    subprocess.run(
        ["scp", "-q", str(Path(__file__).resolve()), f"{host}:/root/sram-probe.py"],
        check=True,
    )
    try:
        r = subprocess.run(
            ["ssh", host, f"python3 /root/sram-probe.py --local {argv[0]}"],
            capture_output=True,
            text=True,
            timeout=60,  # ~600 blocks of uncached word access: well under a second; expiry = box hung
        )
    except subprocess.TimeoutExpired as e:
        part = e.stdout.decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
        log(
            f"sram-probe {argv[0]}: no exit after 60 s (box hung?); output so far:\n{part}"
        )
        return 3
    log(f"sram-probe {argv[0]} rc={r.returncode}\n{(r.stdout + r.stderr).rstrip()}")
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
