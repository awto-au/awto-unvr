#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""List every disk on woomera with its serial: one table, read-only.

  ./scripts/disk-serials.py             # run on the box over ssh, log to tmp/logs/disk-serials.log
  (on the box) disk-serials.py --local

- Columns: dev, size, model, serial, firmware, bus, USB bridge id (vid:pid), by-id name.
- Device letters shift with probe order; the serial is the stable key (scripts/stock-bench.py keys on it).
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOG = HERE.parent / "tmp" / "logs" / "disk-serials.log"
SSH_TIMEOUT_S = (
    30  # lsblk + a handful of udevadm calls on 8 disks; runs in well under 5 s
)


def udev(dev: str) -> dict[str, str]:
    out = subprocess.run(
        ["udevadm", "info", "--query=property", f"--name=/dev/{dev}"],
        capture_output=True,
        text=True,
    ).stdout
    return dict(line.split("=", 1) for line in out.splitlines() if "=" in line)


def usb_id(dev: str) -> str:
    """vid:pid of the nearest USB device above the block device in sysfs."""
    p = Path("/sys/block", dev).resolve()
    for parent in [p, *p.parents]:
        v, i = parent / "idVendor", parent / "idProduct"
        if v.exists() and i.exists():
            return f"{v.read_text().strip()}:{i.read_text().strip()}"
    return "?"


def local() -> int:
    disks = json.loads(
        subprocess.run(
            ["lsblk", "-J", "-d", "-e", "7,1", "-o", "NAME,SIZE,MODEL,SERIAL,REV,TRAN"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout
    )["blockdevices"]
    rows = [("DEV", "SIZE", "MODEL", "SERIAL", "FW", "BUS", "BRIDGE", "BY-ID")]
    for d in disks:
        if d["name"].startswith("zram"):
            continue
        p = udev(d["name"])
        bridge = usb_id(d["name"]) if d["tran"] == "usb" else "-"
        by_id = next((x for x in p.get("DEVLINKS", "").split() if "/by-id/" in x), "-")
        rows.append(
            (
                d["name"],
                d["size"],
                (d["model"] or "").strip(),
                d["serial"] or "-",
                (d["rev"] or "-").strip(),
                d["tran"] or "-",
                bridge,
                by_id.rsplit("/", 1)[-1],
            )
        )
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    for r in rows:
        print("  ".join(c.ljust(w) for c, w in zip(r, widths)))
    return 0


def main() -> int:
    if "--local" in sys.argv:
        return local()
    sys.path.insert(0, str(HERE))
    from _net import WOOMERA_DATA_IP

    subprocess.run(
        [
            "scp",
            "-q",
            str(Path(__file__).resolve()),
            f"root@{WOOMERA_DATA_IP}:/root/disk-serials.py",
        ],
        check=True,
    )
    r = subprocess.run(
        ["ssh", f"root@{WOOMERA_DATA_IP}", "python3 /root/disk-serials.py --local"],
        capture_output=True,
        text=True,
        timeout=SSH_TIMEOUT_S,
    )
    out = r.stdout + r.stderr
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text(out)
    print(out, end="")
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
