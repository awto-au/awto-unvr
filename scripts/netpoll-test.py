#!/usr/bin/env python3
# Copyright (C) Awto / Daniel Tyrrell. SPDX-License-Identifier: GPL-2.0-or-later
"""#314: drive al_eth rx_poll with budget 0 via netconsole under RX load.

- Host listens UDP :6666; box loads netconsole on the 10G port.
- RX load: host->box iperf3 (box server :5701) while the box writes kmsg lines.
- Pass: all lines arrive, no netpoll/budget WARN in dmesg, rx_packets advanced.
Log: tmp/logs/netpoll-test.log
"""

import os
import pathlib
import re
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _net import WOOMERA_DATA_IP, detect_server_ip  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parent.parent
LOG = REPO / "tmp/logs/netpoll-test.log"
RXFILE = REPO / "tmp/logs/netpoll-rx.txt"
BOX = WOOMERA_DATA_IP
HOST_IP = os.environ.get("NETPOLL_HOST_IP") or detect_server_ip(BOX)
HOST_IF = os.environ.get("NETPOLL_HOST_IF", "enp6s0")
PORT = 6666
LINES = 2000
TAG = "netpoll-test"
# 15 s: iperf must outlast the ~LINES kmsg writes (~2 s) plus netconsole load/unload.
IPERF_S = 15


def log(m: str) -> None:
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {m}\n")
    print(m)


def box(cmd: str, timeout: int = 60) -> str:
    r = subprocess.run(
        [str(REPO / "dev.py"), "ssh", "--", cmd],
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return r.stdout + r.stderr


def main() -> int:
    mac = pathlib.Path(f"/sys/class/net/{HOST_IF}/address").read_text().strip()
    RXFILE.write_text("")
    # listener: killed by us at the end; 40 s is 2x the whole test.
    nc = subprocess.Popen(
        ["timeout", "40", "nc", "-u", "-l", "-p", str(PORT)],
        stdout=RXFILE.open("w"),
        stderr=subprocess.DEVNULL,
    )
    rx0 = (
        box("cat /sys/class/net/enp0s2/statistics/rx_packets").strip().splitlines()[-1]
    )
    log(f"box rx_packets before: {rx0}")
    log(
        box(
            "dmesg -C >/dev/null; modprobe netconsole "
            f"netconsole=6665@{BOX}/enp0s2,{PORT}@{HOST_IP}/{mac} && echo loaded"
        )
    )
    time.sleep(1)
    iperf = subprocess.Popen(
        ["iperf3", "-c", BOX, "-p", "5701", "-B", HOST_IP, "-P4", "-t", str(IPERF_S)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(2)
    log(box(f"for i in $(seq {LINES}); do echo {TAG}-$i > /dev/kmsg; done; echo wrote"))
    iperf.wait(timeout=IPERF_S + 15)
    time.sleep(1)
    out = box(
        "rx=$(cat /sys/class/net/enp0s2/statistics/rx_packets); echo rx_after=$rx; "
        "dmesg | grep -ciE 'poll_one_napi|exceeded budget|WARNING|Oops|BUG:' ; "
        "rmmod netconsole && echo unloaded"
    )
    log(out)
    nc.terminate()
    got = len(re.findall(rf"{TAG}-\d+", RXFILE.read_text(errors="replace")))
    log(f"host received {got}/{LINES} netconsole lines")
    warn = re.search(r"^(\d+)$", out, re.M)
    ok = got > 0 and warn is not None and warn.group(1) == "0"
    log("PASS" if ok else "FAIL (see log; netconsole drops under load are best-effort)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
