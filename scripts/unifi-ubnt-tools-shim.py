#!/usr/bin/env python3
"""ubnt-tools wrapper for the UniFi stick (#383): `id` takes board identity from /proc/ubnthal.

Everything else passes through to /sbin/ubnt-tools.real. Installed by unifi-return-to-fedora.py prep.
"""

import os
import re
import subprocess
import sys

REAL = "/sbin/ubnt-tools.real"
INFO = "/proc/ubnthal/system.info"


def info() -> dict[str, str]:
    out = {}
    with open(INFO) as f:
        for line in f:
            k, _, v = line.strip().partition("=")
            out[k] = v
    return out


def main() -> int:
    if sys.argv[1:] != ["id"]:
        os.execv(REAL, ["ubnt-tools", *sys.argv[1:]])  # argv[0] selects the applet
    hal = info()
    real = subprocess.run(
        ["ubnt-tools", "id"],
        executable=REAL,
        capture_output=True,
        text=True,
        check=False,
    ).stdout
    over = {
        "board.sysid": f"0x{hal['systemid']}",
        "board.name": hal["name"],
        "board.shortname": hal["shortname"],
        "board.serialno": re.sub(":", "", hal["serialno"]),
    }
    for line in real.splitlines():
        k, _, v = line.partition("=")
        print(f"{k}={over.get(k, v)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
