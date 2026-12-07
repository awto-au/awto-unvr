# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""scripts/iperf-matrix.py: pure parse/summarise and the client command line."""

import importlib.util
from pathlib import Path

SPEC = importlib.util.spec_from_file_location(
    "iperf_matrix",
    Path(__file__).resolve().parent.parent / "scripts" / "iperf-matrix.py",
)
m = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(m)


def _tcp(bps, retr, cpu):
    return {
        "end": {
            "sum_received": {"bits_per_second": bps},
            "sum_sent": {"retransmits": retr},
            "cpu_utilization_percent": {"host_total": cpu},
        }
    }


def test_parse_tcp():
    r = m.parse(_tcp(9.4e9, 3, 41.5), udp=False)
    assert round(r["mbps"]) == 9400 and r["retr"] == 3 and r["cpu"] == 41.5


def test_parse_udp():
    j = {
        "end": {
            "sum": {"bits_per_second": 8e8, "lost_percent": 0.5},
            "cpu_utilization_percent": {"host_total": 10},
        }
    }
    r = m.parse(j, udp=True)
    assert r["retr"] is None and r["loss_pct"] == 0.5
    assert round(r["mbps"]) == 796 and round(r["offered_mbps"]) == 800


def test_summarise_mean_min_max():
    s = m.summarise(
        [
            {"mbps": 100, "retr": 1, "cpu": 10, "loss_pct": None},
            {"mbps": 300, "retr": 2, "cpu": 30, "loss_pct": None},
        ]
    )
    assert (s["mean"], s["min"], s["max"], s["retr"], s["cpu"]) == (
        200,
        100,
        300,
        3,
        20,
    )


def test_client_argv_pins_port_and_direction():
    a = m.client_argv("h", "1.2.3.4", "enp0s2", 4, True, 15, False)
    assert (
        a[a.index("--bind-dev") + 1] == "enp0s2"
        and "-R" in a
        and a[a.index("-P") + 1] == "4"
    )
    u = m.client_argv("h", "1.2.3.4", "enp0s2", 1, False, 15, True)
    assert "-u" in u and u[u.index("-l") + 1] == "1400" and "-P" not in u
