#!/usr/bin/env python3
"""Boot the staged `unifi` slot once (breadcrumb kernel) at CPU_MHZ and print the console from 'Starting kernel'.

usage: breadcrumb-run.py CPU_MHZ [L2 D,T]   Log: tmp/logs/breadcrumb-run.log
Wait 30 s: kernel death shows within ~1 s of Starting kernel; SP805 guard resets after ~5 s.
"""

import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOG = REPO / "tmp/logs/unvr-console.log"
OUT = REPO / "tmp/logs/breadcrumb-run.log"
WAIT_S = 30  # U-Boot to Starting kernel ~25 s, plus kernel output


def dev(*a):
    return subprocess.run(
        [sys.executable, str(REPO / "dev.py"), *a],
        check=False,
        capture_output=True,
        text=True,
    )


def main() -> int:
    mhz = sys.argv[1]
    l2 = sys.argv[2] if len(sys.argv) > 2 else "3,3"
    dev("boot-next", "unifi")
    dev("boot-next", "cpu", mhz, "--l2", l2)
    mark = len(LOG.read_bytes().splitlines())
    dev("ssh", "--", "systemctl reboot")
    t0 = time.time()
    txt = ""
    while time.time() - t0 < 120:
        time.sleep(3)
        txt = b"\n".join(LOG.read_bytes().splitlines()[mark:]).decode("latin1")
        i = txt.find("Starting kernel")
        if i >= 0 and time.time() - t0 > 0 and len(txt) - i > 0:
            time.sleep(WAIT_S - 25 if WAIT_S > 25 else 5)
            txt = b"\n".join(LOG.read_bytes().splitlines()[mark:]).decode("latin1")
            break
    i = txt.find("Starting kernel")
    out = txt[i : i + 3000] if i >= 0 else txt[-3000:]
    OUT.write_text(out)
    print(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
