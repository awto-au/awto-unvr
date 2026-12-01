#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""List every disk on woomera with its serial: one table, read-only.

  ./scripts/disk-serials.py             # run on the box over ssh, log to tmp/logs/disk-serials.log
  (on the box) disk-serials.py --local

- One table, SATA disks first. LINK = SATA negotiated speed, or USB speed for USB disks.
- USB rows add the adaptor: vid:pid, name, serial, firmware (bcdDevice), kernel driver (uas/usb-storage), port path.
- Device letters shift with probe order; the serial is the stable key (scripts/stock-bench.py keys on it).
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOG = HERE.parent / "tmp" / "logs" / "disk-serials.log"
SSH_TIMEOUT_S = (
    30  # lsblk + a handful of udevadm calls on 8 disks; runs in well under 5 s
)


def attr(d: Path, name: str) -> str:
    try:
        return (d / name).read_text().strip()
    except OSError:
        return "-"


def usb_info(dev: str) -> list[str]:
    """Bridge facts from the nearest USB device above the block device in sysfs."""
    p = Path("/sys/block", dev).resolve()
    driver = next(
        (
            (q / "driver").resolve().name
            for q in p.parents
            if re.fullmatch(r"\d+-[\d.]+:\d+\.\d+", q.name) and (q / "driver").exists()
        ),
        "-",
    )
    for q in p.parents:
        if (q / "idVendor").exists():
            name = f"{attr(q, 'manufacturer')} {attr(q, 'product')}"
            return [
                f"{attr(q, 'idVendor')}:{attr(q, 'idProduct')}",
                name,
                attr(q, "serial"),
                attr(q, "bcdDevice"),
                f"{attr(q, 'speed')} Mb/s",
                driver,
                q.name,
            ]
    return ["?"] * 7


def sata_speed(dev: str) -> str:
    """Negotiated SATA link speed of the ataN port the disk hangs off."""
    for part in Path("/sys/block", dev).resolve().parts:
        if part.startswith("ata") and part[3:].isdigit():
            return attr(Path("/sys/class/ata_link", "link" + part[3:]), "sata_spd")
    return "-"


def table(rows: list[list[str]]) -> None:
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    for r in rows:
        print("  ".join(c.ljust(w) for c, w in zip(r, widths)).rstrip())
    print()


def local() -> int:
    disks = json.loads(
        subprocess.run(
            ["lsblk", "-J", "-d", "-e", "7,1", "-o", "NAME,SIZE,MODEL,SERIAL,REV,TRAN"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout
    )["blockdevices"]
    rows = [
        [
            "DEV",
            "BUS",
            "SIZE",
            "MODEL",
            "DISK SERIAL",
            "DISK FW",
            "LINK",
            "ADAPTOR",
            "ADAPTOR NAME",
            "ADAPTOR SERIAL",
            "ADAPTOR FW",
            "DRIVER",
            "PORT",
        ]
    ]
    for d in sorted(disks, key=lambda x: (x["tran"] != "sata", x["name"])):
        if d["name"].startswith("zram"):
            continue
        row = [
            d["name"],
            d["tran"] or "-",
            d["size"],
            (d["model"] or "").strip(),
            d["serial"] or "-",
            (d["rev"] or "-").strip(),
        ]
        if d["tran"] == "usb":
            vidpid, name, ser, fw, speed, drv, port = usb_info(d["name"])
            rows.append([*row, speed, vidpid, name, ser, fw, drv, port])
        else:
            rows.append([*row, sata_speed(d["name"]), "-", "-", "-", "-", "-", "-"])
    table(rows)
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
