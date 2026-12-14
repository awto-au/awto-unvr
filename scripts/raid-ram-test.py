#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""md RAID5 on tmpfs-backed loop devices on woomera: resync speed + unmap-leak check (#241, #278).

  ./dev.py raid-ram-test [--mode dma|sw] [--secs 20]

- 5 x 300 MB files in /dev/shm -> loop -> md RAID5 (no disks needed).
- dma: al_dma loaded, raid456 uses its DMA_XOR. sw: rmmod al_dma first (reboot after, #23).
- Reports resync MB/s, fio write MB/s, dmaengine-unmap slab before/after, dmesg errors.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _bootsel import ssh  # noqa: E402

import _box  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("raid-ram-test")

REMOTE = r"""
set -u
MODE=%(mode)s; SECS=%(secs)d
cleanup() { mdadm --stop /dev/md/ramtest >/dev/null 2>&1; for l in $(losetup -j /dev/shm/rt0 -O NAME -n; losetup -a | grep /dev/shm/rt | cut -d: -f1); do losetup -d $l; done 2>/dev/null; rm -f /dev/shm/rt?; }
trap cleanup EXIT
cleanup
[ "$MODE" = sw ] && { rmmod al_dma && echo "al_dma unloaded"; }
modprobe loop; modprobe raid456
slab() { grep dmaengine-unmap /proc/slabinfo | awk '{printf "%%s=%%s ", $1, $2}'; echo; }
chans() { for c in /sys/class/dma/dma0chan*; do printf "%%s=%%s " $(basename $c) $(cat $c/bytes_transferred 2>/dev/null); done; echo; }
echo "slab before: $(slab)"
echo "dma bytes before: $(chans)"
dmesg -C
DEVS=""
for i in 0 1 2 3 4; do truncate -s 300M /dev/shm/rt$i; DEVS="$DEVS $(losetup -f --show /dev/shm/rt$i)"; done
echo 200000 > /sys/block/md0/md/sync_speed_min 2>/dev/null
mdadm --create /dev/md/ramtest --run --level=5 --raid-devices=5 --chunk=64 $DEVS >/dev/null 2>&1 || { echo "mdadm create failed"; exit 1; }
MD=$(readlink -f /dev/md/ramtest); B=$(basename $MD)
echo 500000 > /sys/block/$B/md/sync_speed_min; echo 2000000 > /sys/block/$B/md/sync_speed_max
for t in 1 2 3 4 5 6; do cat /sys/block/$B/md/sync_speed 2>/dev/null; grep -q resync /proc/mdstat || break; sleep 1; done | tr '\n' ' '
echo "<- resync KB/s samples"
mdadm --wait /dev/md/ramtest 2>/dev/null
echo "fio write: $(fio --name=w --filename=$MD --rw=write --bs=1M --direct=1 --ioengine=libaio --iodepth=8 --runtime=$SECS --time_based --output-format=terse | cut -d';' -f48) KB/s"
echo "fio randwrite 64k: $(fio --name=rw --filename=$MD --rw=randwrite --bs=64k --direct=1 --ioengine=libaio --iodepth=16 --runtime=$SECS --time_based --output-format=terse | cut -d';' -f48) KB/s"
echo "slab after (array live): $(slab)"
mdadm --stop /dev/md/ramtest >/dev/null 2>&1
echo "dma bytes after: $(chans)"
echo "slab after stop: $(slab)"
echo "dmesg errors:"; dmesg | grep -iE "error|warn|bug|oops|unmap|dma" | head -n 10
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--mode", choices=("dma", "sw"), default="dma")
    ap.add_argument("--secs", type=int, default=20)
    a = ap.parse_args()
    ip = _box.require()
    out = ssh(
        ip,
        "bash -s",
        timeout=240,
        stdin=(REMOTE % {"mode": a.mode, "secs": a.secs}).encode(),
    )
    log(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
