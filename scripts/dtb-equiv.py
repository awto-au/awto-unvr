#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Compare two DTBs for functional equality, ignoring node order and phandle numbers.

- Nodes keyed by path, props sorted; phandle cells rewritten to the target node path.
- Use after a DTS refactor: `build-dtb --tree X`, copy the dtb, refactor, rebuild, compare.
- status = "okay" is dropped (same as absent).
- Dumps `<dtb>.canon.txt` next to each input; exit 0 identical, 1 different.

  ./scripts/dtb-equiv.py before.dtb after.dtb
"""

from __future__ import annotations

import difflib
import struct
import sys
from pathlib import Path

# prop -> (phandle word offset within a stride, stride in words); None stride = every word
PHANDLE_PROPS = {
    "interrupt-parent": (0, 1),
    "msi-parent": (0, 1),
    "wdt-parent": (0, 1),
    "sfp": (0, 1),
    "i2c-bus": (0, 1),
    "nvmem-cells": (0, 1),
    "clocks": (0, 1),
    "thermal-sensors": (0, None),  # phandle then optional cell: first word only
    "interrupt-map": (4, 9),  # pci: 3 addr + 1 irq, phandle, 3 gic cells
}
GPIO_STRIDE3 = ("gpios", "force-power-on-wa", "pwren")


def parse(path: Path) -> dict[str, dict[str, bytes]]:
    d = path.read_bytes()
    (magic, _tot, off_st, off_str, _rsv, _ver, _lc, _bc, _sstr, _sst) = struct.unpack(
        ">10I", d[:40]
    )
    assert magic == 0xD00DFEED
    nodes: dict[str, dict[str, bytes]] = {}
    stack: list[str] = []
    i = off_st
    while True:
        tok = struct.unpack(">I", d[i : i + 4])[0]
        i += 4
        if tok == 1:
            end = d.index(b"\0", i)
            name = d[i:end].decode()
            i = (end + 1 + 3) & ~3
            stack.append(name)
            nodes["/" + "/".join(s for s in stack if s)] = {}
        elif tok == 2:
            stack.pop()
        elif tok == 3:
            ln, noff = struct.unpack(">II", d[i : i + 8])
            i += 8
            ne = d.index(b"\0", off_str + noff)
            pname = d[off_str + noff : ne].decode()
            nodes["/" + "/".join(s for s in stack if s)][pname] = d[i : i + ln]
            i = (i + ln + 3) & ~3
        elif tok == 4:
            continue
        elif tok == 9:
            break
    return nodes


def canon(path: Path) -> list[str]:
    nodes = parse(path)
    ph = {}
    for p, props in nodes.items():
        for k in ("phandle", "linux,phandle"):
            if k in props:
                ph[struct.unpack(">I", props[k])[0]] = p
    out = []
    for p in sorted(nodes):
        out.append(f"{p} {{")
        for k in sorted(nodes[p]):
            v = nodes[p][k]
            # status "okay" == absent (DT default)
            if k in ("phandle", "linux,phandle") or (k == "status" and v == b"okay\0"):
                continue
            spec = PHANDLE_PROPS.get(k)
            if spec is None and (
                k.endswith("gpios") or k.endswith("-supply") or k in GPIO_STRIDE3
            ):
                spec = (0, 3) if not k.endswith("-supply") else (0, 1)
            if spec and len(v) % 4 == 0 and v:
                w = list(struct.unpack(f">{len(v) // 4}I", v))
                off, stride = spec
                idx = (
                    range(len(w))
                    if stride == 1
                    else ([0] if stride is None else range(off, len(w), stride))
                )
                words = [
                    f"<{ph[w[j]]}>" if j in idx and w[j] in ph else f"{w[j]:#x}"
                    for j in range(len(w))
                ]
                out.append(f"  {k} = {' '.join(words)}")
            else:
                out.append(f"  {k} = {v.hex()}")
        out.append("}")
    return out


def main() -> int:
    a, b = Path(sys.argv[1]), Path(sys.argv[2])
    ca, cb = canon(a), canon(b)
    a.with_suffix(".canon.txt").write_text("\n".join(ca) + "\n")
    b.with_suffix(".canon.txt").write_text("\n".join(cb) + "\n")
    diff = list(difflib.unified_diff(ca, cb, str(a), str(b), lineterm="", n=2))
    print("\n".join(diff) if diff else f"IDENTICAL ({len(ca)} canonical lines)")
    return 1 if diff else 0


if __name__ == "__main__":
    sys.exit(main())
