#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Diff awto-uboot `D2 <blk>+0xOFF 0xADDR 0xVAL` register dumps between two boots (#419).

  ./dev.py diag-diff [--log tmp/logs/unvr-console.log] [--good N --bad N] [--list]

- A block = D2 lines following one 'U-Boot 2026' banner; labelled by the stock output before it:
  'PCIE_0: Link up' = good, 'PCIE_0 no link found' = bad, else unknown.
- Default: last good vs last bad block; or last two blocks if labels are not both present.
- Prints registers whose value differs (addr, name, good, bad), and the D2 lines missing on one side.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _repo import REPO, make_log  # noqa: E402

log = make_log("diag-diff", stamped=False)
FAULT = -1  # value stored for a register whose read SErrored
BANNER = re.compile(r"U-Boot 2026")
D2 = re.compile(r"^D2 (\S+) (0x[0-9a-fA-F]+) (0x[0-9a-fA-F]+|FAULT)\s*$")


def parse_blocks(lines: list[str]) -> list[dict]:
    """Split a console log into boots: {label, regs{addr: (name, val)}, line}."""
    blocks: list[dict] = []
    label = "unknown"
    cur = None
    for n, ln in enumerate(lines, 1):
        if "PCIE_0: Link up" in ln:
            label = "good"
        elif "PCIE_0 no link found" in ln:
            label = "bad"
        if BANNER.search(ln):
            cur = {"label": label, "regs": {}, "line": n}
            blocks.append(cur)
            label = "unknown"
            continue
        m = D2.match(ln.strip())
        if m and cur is not None:
            cur["regs"][int(m.group(2), 16)] = (
                m.group(1),
                FAULT if m.group(3) == "FAULT" else int(m.group(3), 16),
            )
    return [b for b in blocks if b["regs"]]


def pick(blocks: list[dict], good: int | None, bad: int | None) -> tuple[dict, dict]:
    if good is not None and bad is not None:
        return blocks[good], blocks[bad]
    g = [b for b in blocks if b["label"] == "good"]
    b = [b for b in blocks if b["label"] == "bad"]
    if g and b:
        return g[-1], b[-1]
    if len(blocks) < 2:
        raise SystemExit("need at least two D2 blocks in the log")
    return blocks[-2], blocks[-1]


def diff(a: dict, b: dict) -> list[tuple]:
    """Rows (addr, name, va, vb); va/vb None when the register is absent on that side."""
    rows = []
    for addr in sorted(set(a["regs"]) | set(b["regs"])):
        ra, rb = a["regs"].get(addr), b["regs"].get(addr)
        if ra is None or rb is None or ra[1] != rb[1]:
            rows.append(
                (addr, (ra or rb)[0], ra[1] if ra else None, rb[1] if rb else None)
            )
    return rows


def fmt(v: int | None) -> str:
    if v is None:
        return "-"
    return "FAULT" if v == FAULT else f"0x{v:08x}"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--log", default=str(REPO / "tmp/logs/unvr-console.log"))
    ap.add_argument("--good", type=int, help="block index (see --list) for side A")
    ap.add_argument("--bad", type=int, help="block index for side B")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()
    lines = Path(args.log).read_text(errors="replace").splitlines()
    blocks = parse_blocks(lines)
    if args.list:
        for i, b in enumerate(blocks):
            log(f"[{i}] line {b['line']} {b['label']} regs={len(b['regs'])}")
        return 0
    a, b = pick(blocks, args.good, args.bad)
    rows = diff(a, b)
    log(f"A={a['label']}@{a['line']} B={b['label']}@{b['line']} differ={len(rows)}")
    for addr, name, va, vb in rows:
        log(f"0x{addr:08x} {name:<28} A={fmt(va)} B={fmt(vb)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
