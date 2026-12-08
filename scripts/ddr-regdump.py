#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Dump the DDR controller / PHY / NB registers at awto-nas# and diff two dumps (#393).

  ./dev.py ddr-regdump dump LABEL     # land (uboot-test --cold), md.l each register -> tmp/ddr-regs-LABEL.txt
  ./dev.py ddr-regdump diff A B       # registers that differ, with the HAL register name

- Run `dump` once with no ddr key (stock 1866) and once after `./dev.py boot-next ddr 2133 once`.
- Registers: every HAL-named uMCTL2 / multiport / PUB register (parsed from the headers) + NB PLL words.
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
AL_DDR = REPO / "uboot-port/board/annapurna/alpine/al_ddr"
# (header, struct, base). Only HAL-named registers are read: gaps in the blocks abort (SError).
BLOCKS = [
    (
        "al_hal_ddr_ctrl_regs_alpine_v2.h",
        "al_dwc_ddr_umctl2_regs_alpine_v2",
        0xF0080000,
    ),
    (
        "al_hal_ddr_ctrl_regs_alpine_v2.h",
        "al_dwc_ddr_umctl2_mp_alpine_v2",
        0xF0080000 + 0x3F8,
    ),
    (
        "al_hal_ddr_phy_regs_alpine_v2.h",
        "al_dwc_ddrphy_top_dwc_ddrphy_pub_alpine_v2",
        0xF0088000,
    ),
]
BLOCKS += [
    ("al_hal_nb_regs_v1_v2.h", "al_nb_global", 0xF0070000),
    ("al_hal_nb_regs_v1_v2.h", "al_nb_dram_channels", 0xF0074800),
]
EXTRA = {
    0xFD860C00: "nbpll.setup_0",
    0xFD860C04: "nbpll.setup_1",
    0xFD860C20: "nbpll.ch_pair0",
    0xF0071000: "nb.cnt_control",
}
BATCH = 12  # md.l commands per console line
LAND_TRIES = 6  # DHCP flake (#399)
LAND_LIMIT_S = 150
# 12 md.l lines of ~40 chars at 115200 baud = ~0.1 s; 15 s = stall bound for a lost console
MD_LIMIT_S = 15
REG_RE = re.compile(r"/\* \[0x([0-9a-f]+)\][^\n]*\*/\s*uint32_t (\w+)(?:\[(\d+)\])?;")
LINE_RE = re.compile(r"(?:\[[\d:.]+\]\s*)?([0-9a-f]{8}): ([0-9a-f]{8})")


def named_regs() -> dict[int, str]:
    regs = dict(EXTRA)
    for hdr, struct, base in BLOCKS:
        txt = (AL_DDR / hdr).read_text()
        body = txt[txt.index(f"struct {struct} {{") :]
        body = body[: body.index("\n};")]
        for m in REG_RE.finditer(body):
            off, name, n = int(m.group(1), 16), m.group(2), int(m.group(3) or 1)
            for i in range(n):
                regs[base + off + 4 * i] = name + (f"[{i}]" if m.group(3) else "")
    return regs


def dev(*a: str, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run(
        [DEV, *a], capture_output=True, text=True, errors="replace", timeout=timeout
    )


def dump(label: str, here: bool = False) -> int:
    for _ in range(0 if here else LAND_TRIES):
        if not dev("uboot-test", "--cold", timeout=LAND_LIMIT_S).returncode:
            break
    else:
        if not here:
            log("landing failed")
            return 1
    names = named_regs()
    addrs = sorted(names)
    words: dict[int, int] = {}
    for i in range(0, len(addrs), BATCH):
        chunk = addrs[i : i + BATCH]
        off = CONSOLE.stat().st_size
        # the typed command echoes "${m}END"; only the executed echo prints "DDREND"
        cmd = (
            "setenv m DDR; "
            + "; ".join(f"md.l 0x{a:x} 1" for a in chunk)
            + "; echo ${m}END"
        )
        dev("console-send", "--expect", "DDREND", "--timeout", str(MD_LIMIT_S), cmd)
        time.sleep(0.5)  # last echo lines flush into the log file
        with CONSOLE.open("rb") as f:
            f.seek(off)
            for line in f.read().decode(errors="replace").splitlines():
                m = LINE_RE.match(line)
                if m:
                    words[int(m.group(1), 16)] = int(m.group(2), 16)
        if not all(a in words for a in chunk):
            log(f"missing words near {chunk[0]:#x} (abort or console loss)")
            break
    log(f"{len(words)} of {len(addrs)} registers read")
    out = REPO / "tmp" / f"ddr-regs-{label}.txt"
    out.write_text(
        "".join(
            f"{a:08x} {w:08x} {names.get(a, '')}\n" for a, w in sorted(words.items())
        )
    )
    log(f"wrote {out}")
    return 0


def load(label: str) -> dict[int, int]:
    p = REPO / "tmp" / f"ddr-regs-{label}.txt"
    return {
        int(x.split()[0], 16): int(x.split()[1], 16) for x in p.read_text().splitlines()
    }


def diff(a: str, b: str) -> int:
    da, db = load(a), load(b)
    nm = named_regs()
    n = 0
    for addr in sorted(set(da) | set(db)):
        if da.get(addr) != db.get(addr):
            n += 1
            fa = "-" if addr not in da else f"{da[addr]:08x}"
            fb = "-" if addr not in db else f"{db[addr]:08x}"
            print(f"{addr:08x} {nm.get(addr, ''):22} {a}={fa} {b}={fb}")
    print(f"{n} registers differ of {len(set(da) | set(db))}")
    return 0


if __name__ == "__main__":
    if len(sys.argv) in (3, 4) and sys.argv[1] == "dump":
        sys.exit(dump(sys.argv[2], here=sys.argv[3:] == ["--here"]))
    if len(sys.argv) == 4 and sys.argv[1] == "diff":
        sys.exit(diff(sys.argv[2], sys.argv[3]))
    sys.exit(__doc__)
