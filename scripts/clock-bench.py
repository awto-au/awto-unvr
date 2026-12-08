#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Short benchmark set to compare CPU clock / L2 latency settings on woomera (#29). Runs over ssh.

  ./dev.py clock-bench [LABEL]      # appends results to bench-history/clock-bench.jsonl
  ./dev.py clock-bench --mem [LABEL]  # DRAM bandwidth only: scripts/membw.c built on the box (#393)

- Each test 3 s, one core unless stated, stress-ng bogo ops/s (real time, arch timer = NB/16, clock-independent).
- int64: registers only (core clock). matrixprod: L1-resident FP. cache-l2: 1 MiB working set (L2 hits).
- memrate: DRAM bandwidth. cpu4-all: all four cores, all methods (mixed).
- Prints CPU PLL MHz and L2CTLR latencies so each row names the setting it measured.
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _net import WOOMERA_DATA_IP  # noqa: E402
from _repo import REPO, make_log  # noqa: E402

log = make_log("clock-bench")
RUN_S = 3
TESTS = {
    "int64": "--cpu 1 --cpu-method int64",
    "matrixprod": "--cpu 1 --cpu-method matrixprod",
    "cache-l2": "--cache 1 --cache-size 1M",
    "memrate": "--memrate 1 --memrate-bytes 64M",
    "cpu4-all": "--cpu 4 --cpu-method all",
}
OUT = REPO / "bench-history" / "clock-bench.jsonl"
MEM_RUNS = 3  # per thread count; the median is recorded (runs are ~1 s each)


def box(cmd: str, timeout: int) -> str:
    r = subprocess.run(
        ["ssh", f"root@{WOOMERA_DATA_IP}", cmd],
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return r.stdout + r.stderr


def mem_bench() -> dict:
    """Read/write/copy MB/s at 1 and 4 threads; arch timer MHz names the DDR rate (NB ch0 / 16)."""
    subprocess.run(
        ["scp", "-q", str(HERE / "membw.c"), f"root@{WOOMERA_DATA_IP}:/root/membw.c"],
        check=True,
        timeout=30,
    )
    out = box("gcc -O3 -pthread -o /root/membw /root/membw.c 2>&1", 60)
    res: dict = {
        "timer": box("dmesg | grep -o 'timer running at [0-9.]*MHz'", 20).strip()
    }
    for nt in (1, 4):
        runs = []
        for _ in range(MEM_RUNS):
            o = box(
                f"/root/membw {nt}", 60
            )  # 6 iterations x 3 kernels x 64 MiB per thread
            m = re.search(r"read=(\d+) write=(\d+) copy=(\d+)", o)
            if not m:
                raise RuntimeError(f"membw {nt}: {out}{o}")
            runs.append([int(x) for x in m.groups()])
        for i, k in enumerate(("read", "write", "copy")):
            res[f"{k}{nt}"] = sorted(r[i] for r in runs)[len(runs) // 2]
    return res


def main() -> int:
    args = [a for a in sys.argv[1:] if a != "--mem"]
    label = args[0] if args else ""
    if "--mem" in sys.argv:
        row = {"t": time.strftime("%FT%T%z"), "label": label, **mem_bench()}
        log(json.dumps(row))
        with OUT.open("a") as f:
            f.write(json.dumps(row) + "\n")
        return 0
    setting = box(
        "python3 /root/cpu-pll.py --local status 2>/dev/null | grep -o \"'mhz': [0-9.]*\"; "
        "insmod /root/pll_probe.ko l2read=1 2>/dev/null; dmesg | grep 'pll_probe: L2CTLR' | tail -1 | "
        "grep -o 'data_lat=[0-9] tag_lat=[0-9]'",
        30,  # two quick reads; a hang shows as expiry
    ).split()
    row = {"t": time.strftime("%FT%T%z"), "label": label, "setting": " ".join(setting)}
    for name, args in TESTS.items():
        # RUN_S of load + stress-ng start-up; 4x covers a slow ssh start
        out = box(
            f"stress-ng {args} --timeout {RUN_S}s --metrics-brief 2>&1", RUN_S * 4 + 10
        )
        rates = [
            float(m.group(1))
            for m in re.finditer(
                r"\]\s+\S+\s+\d+\s+[\d.]+\s+[\d.]+\s+[\d.]+\s+([\d.]+)", out
            )
        ]
        row[name] = round(sum(rates), 2) if rates else None
    log(json.dumps(row))
    with OUT.open("a") as f:
        f.write(json.dumps(row) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
