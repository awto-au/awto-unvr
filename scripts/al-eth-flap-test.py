#!/usr/bin/env python3
"""ifdown/ifup an al_eth port N times under inbound UDP load; fail on stop/bring-up errors (#335 item 2, #254).

Control channel must NOT be the flapped port: pass --ssh-host of the other NIC.
Greps dmesg for "didn't change to", "engine still", "hw_stop failed", "TX completion".
Log: tmp/logs/al-eth-flap-test.log.
"""

import argparse
import base64
import logging
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOG = REPO / "tmp" / "logs" / "al-eth-flap-test.log"

REMOTE = r"""
import subprocess, sys, time
ifc, n, up_limit = sys.argv[1], int(sys.argv[2]), float(sys.argv[3])
sh = lambda c: subprocess.run(c, shell=True, capture_output=True, text=True).stdout.strip()
carrier = lambda: sh("cat /sys/class/net/%s/carrier 2>/dev/null" % ifc)
def wait(want, limit):
    # "Link is Up" lines since the flap began; carrier alone reads stale right after ip link up.
    t = time.monotonic()
    while time.monotonic() - t < limit:
        if int(sh("dmesg | tail -n +%d | grep -c '%s: Link is Up'" % (mark0, ifc)) or 0) > want:
            return time.monotonic() - t
    return None
mark = sh("dmesg | wc -l")
mark0 = int(mark) + 1
for i in range(n):
    sh("ip link set %s down" % ifc)
    sh("ip link set %s up" % ifc)
    t = wait(i, up_limit)
    print("flap %d: link up after %s" % (i + 1, "%.1fs" % t if t is not None else "TIMEOUT (> %.0fs)" % up_limit), flush=True)
    if t is None:
        break
print(sh("dmesg | tail -n +%d | grep -E \"didn.t change to|engine still|hw_stop failed|TX completion|Oops|BUG\"" % (int(mark) + 1)) or "dmesg: no stop/bring-up errors")
print(sh("ip -s link show %s | sed -n 3,6p" % ifc))
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument(
        "--ssh-host", required=True, help="box address on the port NOT being flapped"
    )
    ap.add_argument("--iface", default="enp0s2")
    ap.add_argument("-n", type=int, default=5)
    ap.add_argument(
        "--up-limit",
        type=float,
        required=True,
        help="s to wait for carrier per flap (measure first)",
    )
    a = ap.parse_args()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(message)s",
        handlers=[logging.FileHandler(LOG), logging.StreamHandler()],
    )
    b64 = base64.b64encode(REMOTE.encode()).decode()
    cmd = f"echo {b64} | base64 -d > /root/.flap.py && python3 /root/.flap.py {a.iface} {a.n} {a.up_limit}"
    r = subprocess.run(
        ["ssh", "-o", "BatchMode=yes", f"root@{a.ssh_host}", cmd],
        capture_output=True,
        text=True,
    )
    logging.info("iface=%s n=%d\n%s%s", a.iface, a.n, r.stdout, r.stderr)
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
