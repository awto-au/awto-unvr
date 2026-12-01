#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Read-only probe of an unknown disk full of JPEG fragments (#389). Runs ON woomera, stdlib only.

  ./scripts/disk-photo-probe.py            # copies itself to the box, runs it, logs to tmp/logs/
  (on the box) disk-photo-probe.py DEV MIRROR_DIR

- Samples 1 MiB every 1 GiB: non-zero fraction + JPEG header count (Exif SOI at 4 KiB alignment).
- Checks start and end of DEV for md / LVM / bcache / NTFS / ZFS magics.
- Hashes the first 4 KiB of up to 60 sampled JPEGs, then walks MIRROR_DIR *.jpg/*.jpeg for the same hash.
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import sys
from pathlib import Path

DEV_DEFAULT = "/dev/disk/by-id/ata-Samsung_SSD_870_EVO_500GB_S5Y1NF1R404852D"
MIRROR_DEFAULT = "/srv/mirror"
GIB = 1 << 30
MIB = 1 << 20
MAGICS = {
    "md": bytes.fromhex("fc4e2ba9"),
    "lvm": b"LABELONE",
    "bcache": bytes.fromhex("c68573f64e1a45ca"),
    "ntfs": b"NTFS    ",
    "zfs": bytes.fromhex("0cb1ba00"),
}


def scan_magics(f, size: int) -> list[str]:
    hits = []
    for name, off in (("start", 0), ("end", size - 4 * MIB)):
        f.seek(off)
        buf = f.read(4 * MIB)
        for kind, magic in MAGICS.items():
            pos = buf.find(magic)
            if pos >= 0:
                hits.append(f"{name}+{pos}: {kind}")
    return hits


def sample(f, size: int, needles: dict[bytes, int]) -> tuple[int, int, int]:
    windows = nonzero = jpegs = 0
    for off in range(0, size - MIB, GIB):
        f.seek(off)
        buf = f.read(MIB)
        windows += 1
        if buf.count(0) != len(buf):
            nonzero += 1
        for p in range(0, len(buf) - 4096, 4096):
            if buf[p : p + 4] == b"\xff\xd8\xff\xe1":
                jpegs += 1
                if len(needles) < 60:
                    needles[hashlib.sha1(buf[p : p + 4096]).digest()] = off + p
    return windows, nonzero, jpegs


def walk(mirror: str, needles: dict[bytes, int]) -> list[str]:
    found = []
    for root, _dirs, files in os.walk(mirror):
        for name in files:
            if not name.lower().endswith((".jpg", ".jpeg")):
                continue
            p = os.path.join(root, name)
            try:
                with open(p, "rb") as g:
                    h = hashlib.sha1(g.read(4096)).digest()
            except OSError:
                continue
            if h in needles:
                found.append(f"disk@{needles[h]} == {p}")
    return found


def on_box(dev: str, mirror: str) -> int:
    size = (
        int(
            Path(
                "/sys/class/block", os.path.basename(os.path.realpath(dev)), "size"
            ).read_text()
        )
        * 512
    )
    needles: dict[bytes, int] = {}
    with open(dev, "rb") as f:
        print("magics:", scan_magics(f, size) or "none")
        w, nz, j = sample(f, size, needles)
    print(
        f"sampled {w} x 1 MiB: {nz} non-zero, {j} Exif JPEG headers; {len(needles)} needles"
    )
    print("mirror matches:", walk(mirror, needles) or "none")
    return 0


def main() -> int:
    if len(sys.argv) > 1:
        return on_box(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else MIRROR_DEFAULT)
    here = Path(__file__).resolve()
    sys.path.insert(0, str(here.parent))
    from _net import WOOMERA_DATA_IP

    subprocess.run(
        ["scp", "-q", str(here), f"root@{WOOMERA_DATA_IP}:/root/disk-photo-probe.py"],
        check=True,
    )
    return subprocess.run(
        [
            "ssh",
            f"root@{WOOMERA_DATA_IP}",
            f"python3 /root/disk-photo-probe.py {DEV_DEFAULT} {MIRROR_DEFAULT}",
        ]
    ).returncode


if __name__ == "__main__":
    sys.exit(main())
