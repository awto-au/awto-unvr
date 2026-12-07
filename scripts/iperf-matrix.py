#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""iperf3 matrix from woomera to this host over one NIC: TCP 1/2/4 streams x fwd/-R, UDP 1400 B.

  ./dev.py iperf-matrix --iface enp0s2 [--host-iface enp8s0] [--duration 15] [--repeats 3]

- Server = a private iperf3 on this host, pinned with -B/--bind-dev to --host-iface: the reverse (-R) leg leaves
  through the server's socket, so an unpinned server sends out of whichever NIC the route picks (#170, 941 Mbit/s on a 10G test).
- Client runs on the box, pinned with -B <nic ip> --bind-dev <iface>; -B alone does not pin the egress port (#170).
- One NIC per invocation. Writes tmp/logs/iperf-matrix-<stamp>.{json,md}; the .md table is the report.
- Throughput above the link rate = traffic left by another port: the case is flagged INVALID (#315).
"""

from __future__ import annotations

import argparse
import json
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import _box  # noqa: E402
from _net import WOOMERA_NIC_IPS  # noqa: E402
from _repo import REPO, make_log  # noqa: E402

log = make_log("iperf-matrix")
SERVER_PORT = 5711  # private, not the always-on :5701
# omit 2 s TCP slow-start; iperf3 connects in < 1 s on a LAN: limit = duration + 2 + 8 s, then fail with the case named
OMIT_S = 2
SLACK_S = 8
TCP_CASES = [(p, rev) for p in (1, 2, 4) for rev in (False, True)]
UDP_PAYLOAD = 1400


def parse(j: dict, udp: bool) -> dict:
    """Pure: one iperf3 -J result -> Mbit/s, retransmits (TCP), loss % (UDP), box CPU %."""
    end = j["end"]
    if udp:
        s = end["sum"]
        # -b 0 floods: bits_per_second is what was offered; goodput = offered x (1 - loss)
        loss = s.get("lost_percent") or 0.0
        return {
            "mbps": s["bits_per_second"] / 1e6 * (1 - loss / 100),
            "offered_mbps": s["bits_per_second"] / 1e6,
            "retr": None,
            "loss_pct": loss,
            "cpu": end["cpu_utilization_percent"]["host_total"],
        }
    rcv = end["sum_received"]["bits_per_second"] / 1e6
    return {
        "mbps": rcv,
        "retr": end["sum_sent"].get("retransmits"),
        "loss_pct": None,
        "cpu": end["cpu_utilization_percent"]["host_total"],
    }


def summarise(runs: list[dict]) -> dict:
    m = [r["mbps"] for r in runs]
    retr = [r["retr"] for r in runs if r["retr"] is not None]
    cpu = [r["cpu"] for r in runs]
    loss = [r["loss_pct"] for r in runs if r["loss_pct"] is not None]
    return {
        "mean": statistics.fmean(m),
        "min": min(m),
        "max": max(m),
        "retr": sum(retr) if retr else None,
        "cpu": statistics.fmean(cpu),
        "loss": statistics.fmean(loss) if loss else None,
    }


def host_ip(iface: str) -> str:
    out = subprocess.run(
        ["ip", "-4", "-o", "addr", "show", "dev", iface],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.split()
    return out[out.index("inet") + 1].split("/")[0]


def link_mbps(box: str, iface: str) -> float:
    r = subprocess.run(
        [
            "ssh",
            *_box.SSH_OPTS_BATCH,
            f"root@{box}",
            f"cat /sys/class/net/{iface}/speed",
        ],
        capture_output=True,
        text=True,
        timeout=20,
    )
    return float(r.stdout.strip())


def start_server(host: str, iface: str) -> subprocess.Popen:
    subprocess.run(["pkill", "-f", f"^iperf3 -s -p {SERVER_PORT}"], check=False)
    return subprocess.Popen(
        ["iperf3", "-s", "-p", str(SERVER_PORT), "-B", host, "--bind-dev", iface],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


SSH_TRIES = (
    3  # rc 255 = ssh could not connect (control path blip), not an iperf failure
)


def run_case(box: str, argv: list[str], limit_s: int) -> dict:
    try:
        for _ in range(SSH_TRIES):
            r = subprocess.run(
                ["ssh", *_box.SSH_OPTS_BATCH, f"root@{box}", " ".join(argv)],
                capture_output=True,
                text=True,
                timeout=limit_s,
            )
            if r.returncode != 255:
                break
    except subprocess.TimeoutExpired:
        # killing ssh leaves the box-side client running and the server 'busy' for every later case
        subprocess.run(
            ["ssh", *_box.SSH_OPTS_BATCH, f"root@{box}", "pkill -x iperf3"],
            check=False,
            timeout=20,
        )
        raise
    if r.returncode:
        raise RuntimeError(f"rc={r.returncode}: {(r.stdout + r.stderr)[-200:]}")
    return json.loads(r.stdout)


def client_argv(target, local_ip, iface, streams, rev, secs, udp):
    a = ["iperf3", "-c", target, "-p", str(SERVER_PORT), "-B", local_ip]
    a += ["--bind-dev", iface, "-t", str(secs), "-J"]
    if udp:
        a += ["-u", "-b", "0", "-l", str(UDP_PAYLOAD)]
    else:
        a += ["-P", str(streams), "-O", str(OMIT_S)]
    return a + (["-R"] if rev else [])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--iface", required=True, help="box NIC under test, e.g. enp0s2")
    ap.add_argument(
        "--host-iface",
        default="enp8s0",
        help="this host's NIC the server address is read from",
    )
    ap.add_argument("--duration", type=int, default=15)
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--no-udp", action="store_true")
    a = ap.parse_args()

    box = _box.require()
    local = WOOMERA_NIC_IPS[a.iface]
    target = host_ip(a.host_iface)
    link = link_mbps(box, a.iface)
    kernel = subprocess.run(
        ["ssh", *_box.SSH_OPTS_BATCH, f"root@{box}", "uname -r"],
        capture_output=True,
        text=True,
        timeout=20,
    ).stdout.strip()
    log(
        f"box {box} {a.iface} {local} link {link:.0f} Mb/s kernel {kernel} -> {target} ({a.host_iface}) :{SERVER_PORT}"
    )
    cases = [
        (f"TCP -P{p}{' -R' if rev else ''}", p, rev, False) for p, rev in TCP_CASES
    ]
    if not a.no_udp:
        cases += [
            (f"UDP {UDP_PAYLOAD} B{' -R' if rev else ''}", 1, rev, True)
            for rev in (False, True)
        ]
    results = []
    server = start_server(target, a.host_iface)
    try:
        run_cases(a, cases, box, local, target, link, results)
    finally:
        server.terminate()
    return write_report(a, results, box, local, target, link, kernel)


def run_cases(a, cases, box, local, target, link, results):
    for name, streams, rev, udp in cases:
        argv = client_argv(target, local, a.iface, streams, rev, a.duration, udp)
        runs = []
        for i in range(a.repeats):
            try:
                runs.append(
                    parse(run_case(box, argv, a.duration + OMIT_S + SLACK_S), udp)
                )
            except Exception as e:  # noqa: BLE001
                log(f"FAIL {name} run {i + 1}: {e}")
        if not runs:
            results.append({"case": name, "cmd": " ".join(argv), "failed": True})
            continue
        s = summarise(runs)
        s.update(
            case=name, cmd=" ".join(argv), runs=runs, invalid=s["max"] > link * 1.02
        )
        results.append(s)
        log(
            f"{name}: {s['mean']:.0f} Mbit/s ({s['min']:.0f}-{s['max']:.0f}) retr={s['retr']} cpu={s['cpu']:.0f}%"
            + (" INVALID" if s["invalid"] else "")
        )


def write_report(a, results, box, local, target, link, kernel) -> int:
    stamp = time.strftime("%Y%m%d-%H%M%S")
    out = REPO / "tmp" / "logs" / f"iperf-matrix-{stamp}"
    meta = {
        "box": box,
        "iface": a.iface,
        "local_ip": local,
        "server": target,
        "link_mbps": link,
        "kernel": kernel,
        "duration_s": a.duration,
        "repeats": a.repeats,
    }
    out.with_suffix(".json").write_text(
        json.dumps({"meta": meta, "results": results}, indent=1)
    )
    md = [
        f"woomera {a.iface} ({local}, {link:.0f} Mb/s) -> {target}:{SERVER_PORT}, kernel {kernel}, {a.duration} s x {a.repeats}",
        "",
        "| case | mean Mbit/s | min-max | retr | UNVR CPU % | command |",
        "|---|---|---|---|---|---|",
    ]
    for r in results:
        if r.get("failed"):
            md.append(f"| {r['case']} | FAILED | | | | `{r['cmd']}` |")
            continue
        flag = " INVALID" if r["invalid"] else ""
        retr = "-" if r["retr"] is None else r["retr"]
        md.append(
            f"| {r['case']}{flag} | {r['mean']:.0f} | {r['min']:.0f}-{r['max']:.0f} | {retr} | {r['cpu']:.0f} | `{r['cmd']}` |"
        )
    out.with_suffix(".md").write_text("\n".join(md) + "\n")
    log(f"wrote {out}.json and .md")
    return 1 if any(r.get("failed") or r.get("invalid") for r in results) else 0


if __name__ == "__main__":
    sys.exit(main())
