#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""N repeated 10G host->box iperf3 runs + box rx drop counters; mean/spread for an A/B.

  ./dev.py eth-rx-ab --label base|barrier [--runs 5] [--secs 15]

- Host route to the box's 10G address must already be set (enp6s0 /32 route).
- Box iperf3 server is (re)started on :5701. Log tmp/logs/eth-rx-ab.log.
"""

from __future__ import annotations

import argparse
import re
import statistics
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _bootsel import ssh  # noqa: E402

import _box  # noqa: E402
from _net import WOOMERA_DATA_IP as TEN_G_IP  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("eth-rx-ab")


def counters(ip: str) -> dict[str, int]:
    out = ssh(ip, "ethtool -S enp0s2")
    return {
        m[1]: int(m[2])
        for m in re.finditer(
            r"(queue_\d_rx_(?:dropped|empty_ring|refill_fail)):\s+(\d+)", out
        )
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--label", required=True)
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--secs", type=int, default=15)
    a = ap.parse_args()
    ip = _box.require()
    ssh(ip, "pkill -x iperf3; setsid iperf3 -s -p 5701 -D")
    before = counters(ip)
    rates = []
    for i in range(a.runs):
        r = subprocess.run(
            [
                "iperf3",
                "-c",
                TEN_G_IP,
                "-p",
                "5701",
                "-t",
                str(a.secs),
                "-P",
                "4",
                "-f",
                "m",
            ],
            capture_output=True,
            text=True,
            timeout=a.secs + 30,
            check=False,
        )
        m = re.findall(r"\[SUM\].*?([\d.]+) Mbits/sec\s+receiver", r.stdout)
        rates.append(float(m[-1]) / 1000 if m else float("nan"))
        log(f"{a.label} run {i + 1}: {rates[-1]:.2f} Gbit/s")
    after = counters(ip)
    delta = {k: after[k] - before[k] for k in after if after[k] != before[k]}
    log(
        f"{a.label}: mean {statistics.mean(rates):.2f} sd {statistics.pstdev(rates):.2f} "
        f"min {min(rates):.2f} max {max(rates):.2f} Gbit/s; counter deltas {delta}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
