#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""oot-compat - build each modules/al_* against a kernel build dir, per-module, keep going (#401).

- Usage: scripts/oot-compat.py KDIR [OUTDIR]; KDIR = O= dir of a configured+built kernel.
- Copies each module to OUTDIR (default tmp/oot-compat) so modules/ stays clean; `make -k`.
- Log: tmp/logs/oot-compat.log (full make output + error lines per module).
- Stall guard: no output for 60 s kills the module build.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _kbuild import CC_ARG, OOT_MODULES, SHIM_DIR  # noqa: E402
from _repo import REPO, TMP, make_log  # noqa: E402

log = make_log("oot-compat")
STALL_S = 60


def build(kdir: str, src: Path, dst: Path, extra: list[str]) -> tuple[int, list[str]]:
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(src, dst)
    env = dict(os.environ, ARCH="arm64", CROSS_COMPILE="aarch64-linux-gnu-")
    p = subprocess.Popen(
        ["make", "-k", "-C", kdir, f"M={dst}", *CC_ARG, *extra, "-j8", "modules"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    import selectors

    sel = selectors.DefaultSelector()
    sel.register(p.stdout, selectors.EVENT_READ)
    errs: list[str] = []
    while p.poll() is None:
        if not sel.select(STALL_S):
            p.kill()
            errs.append(f"STALL: no output for {STALL_S} s, killed")
            break
        line = p.stdout.readline()
        if line:
            if (
                "error:" in line
                or "warning:" in line
                or "Error " in line
                or "ERROR:" in line
                or "WARNING:" in line
            ):
                errs.append(line.rstrip())
    rest = p.stdout.read() or ""
    for line in rest.splitlines():
        if (
            "error:" in line
            or "warning:" in line
            or "Error " in line
            or "ERROR:" in line
            or "WARNING:" in line
        ):
            errs.append(line)
    return p.wait(), errs


def main() -> int:
    kdir = sys.argv[1]
    out = Path(sys.argv[2]) if len(sys.argv) > 2 else TMP / "oot-compat"
    jobs = []
    for m in OOT_MODULES:
        if m == "al_eth":
            jobs += [
                ("al_eth_1g", m, ["MODULE_VARIANT=1g"]),
                ("al_eth_10g", m, ["MODULE_VARIANT=10g"]),
            ]
        else:
            jobs.append((m, m, []))
    for name, m, extra in jobs:
        t = time.time()
        rc, errs = build(kdir, REPO / "modules" / m, out / name, extra)
        log(f"== {name}: rc={rc} errors/warnings={len(errs)} ({time.time() - t:.0f} s)")
        for e in errs:
            log("   " + e)
    return 0


if __name__ == "__main__":
    sys.exit(main())
