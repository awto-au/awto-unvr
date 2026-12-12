#!/usr/bin/env python3
"""Run the staged boottest payload once on the box and print its console output.

usage: boottest-run.py [CPU_MHZ] [L2 D,T]   (box must be up in Linux)
One-shot: cpu_mhz_once/l2_lat_once + bootonce=unifi, then reboot. Log: tmp/logs/boottest-run.log
"""
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOG = REPO / "tmp/logs/unvr-console.log"
OUT = REPO / "tmp/logs/boottest-run.log"
WAIT_S = 100  # boot ~25 s + SOAK payload ~60 s + margin; hang guard resets at ~17 s of silence


def dev(*a):
    return subprocess.run([sys.executable, str(REPO / "dev.py"), *a], check=False, capture_output=True, text=True)


def main() -> int:
    mhz = sys.argv[1] if len(sys.argv) > 1 else None
    l2 = sys.argv[2] if len(sys.argv) > 2 else "3,3"
    dev("boot-next", "unifi")
    if mhz:
        dev("boot-next", "cpu", mhz, "--l2", l2)
    mark = len(LOG.read_bytes().splitlines())
    dev("ssh", "--", "systemctl reboot")
    t0 = time.time()
    txt = ""
    while time.time() - t0 < WAIT_S:
        time.sleep(3)
        lines = LOG.read_bytes().splitlines()[mark:]
        txt = b"\n".join(lines).decode("latin1")
        if "BOOTTEST DONE" in txt:
            break
    i = txt.find("BOOTTEST start")
    out = txt[i:] if i >= 0 else txt[-3000:]
    OUT.write_text(out)
    print(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
