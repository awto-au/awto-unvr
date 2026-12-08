#!/usr/bin/env python3
"""Inject a masked al_eth vector on the box and check the stuck-vector watchdog recovers it (#379).

Runs a short /dev/mem RMW on the box via ssh (one 32-bit read, one write),
then polls dmesg + the mask bit. Log: tmp/logs/al-eth-stuck-vector-test.log.
Doc: docs/al-eth-stuck-vector-box-test.md.
"""

import argparse
import base64
import logging
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOG = REPO / "tmp" / "logs" / "al-eth-stuck-vector-test.log"

# BAR0 phys base per port (lspci -s 00:0N.0), main_iofic at BAR0+0x1C000,
# ctrl[group] stride 0x40, int_mask_grp at +0x10. group B = rx, C = tx.
BARS = {"10g": 0xFE040000, "1g": 0xFE000000}
IOFIC = 0x1C000
GROUP = {"rx": 1, "tx": 2}

REMOTE = r"""
import mmap, os, struct, subprocess, sys, time
bar, grp, q, win = int(sys.argv[1], 0), int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
off = 0x1C000 + grp * 0x40 + 0x10
page = off & ~0xFFF
fd = os.open("/dev/mem", os.O_RDWR | os.O_SYNC)
m = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=bar + page)
po = off - page
rd = lambda: struct.unpack("<I", m[po:po + 4])[0]
before = rd()
m[po:po + 4] = struct.pack("<I", before | (1 << q))
print("mask before=%#x written=%#x" % (before, before | (1 << q)))
t0 = time.monotonic()
while time.monotonic() - t0 < win:
    if not rd() & (1 << q):
        print("mask bit cleared after %.2fs (mask=%#x)" % (time.monotonic() - t0, rd()))
        break
else:
    print("mask bit STILL SET after %.1fs (mask=%#x)" % (win, rd()))
print(subprocess.run("dmesg | grep 'vector masked' | tail -3", shell=True, capture_output=True, text=True).stdout)
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", choices=BARS, default="10g")
    ap.add_argument("--dir", choices=GROUP, default="rx")
    ap.add_argument("-q", type=int, default=3, help="queue number")
    # Window: watchdog 1 s tick x 2 stuck ticks + NAPI poll = ~3 s expected; 1.25x = 3.75 s.
    ap.add_argument("--window", type=float, default=3.75)
    a = ap.parse_args()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(message)s",
        handlers=[logging.FileHandler(LOG), logging.StreamHandler()],
    )
    b64 = base64.b64encode(REMOTE.encode()).decode()
    cmd = f"echo {b64} | base64 -d > /root/.stuckvec.py && python3 /root/.stuckvec.py {BARS[a.port]:#x} {GROUP[a.dir]} {a.q} {a.window}"
    r = subprocess.run(
        [sys.executable, str(REPO / "scripts" / "ssh-woomera.py"), "--", cmd],
        capture_output=True,
        text=True,
    )
    logging.info("port=%s dir=%s q=%d\n%s%s", a.port, a.dir, a.q, r.stdout, r.stderr)
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
