#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Benchmark Ubiquiti's stock 4.19.152 kernel entirely from RAM, no root disk (#422).

  ./dev.py stock-ram-bench build   # stage fio/iperf3/7z closures on the box, build tmp/stock4/ram-initrd.cpio.gz
  ./dev.py stock-ram-bench stage   # install /boot/awto/stock4 (stock uImage + live.dtb + this initrd + stock cmdline)

- Run `./dev.py stock-boot-initrd listen` and `iperf3 -s` on the dev host first; results arrive over TCP.
- Return: the init ends with SysRq-b; bootonce is already consumed, so the box comes back on the default profile.
- Stock clocks: `boot-next cpu 1700 --l2 3,3` and `boot-next ddr stock` before `boot-next stock4 --reboot`.
"""

from __future__ import annotations

import gzip
import importlib.util
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import _box  # noqa: E402
from _net import WOOMERA_DATA_IP, detect_server_ip  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("stock-ram-bench")
ROOT = HERE.parent
OUT = ROOT / "tmp" / "stock4"
SECTIONS = ROOT / "tmp" / "sections"
LIVE_DTB = ROOT / "docs" / "hw-reference" / "20260816-104601" / "live.dtb"
BOOTARGS = (
    "pci=pcie_bus_perf console=ttyS0,115200 sysid=ea16 ubnthal.sysid=ea16 reboot=warm"
)
# tar of ~60 MB of libs from the Debian rootfs and Fedora: 60 s stall bound.
SSH_TIMEOUT_S = 60

_spec = importlib.util.spec_from_file_location("sbi", HERE / "stock-boot-initrd.py")
sbi = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sbi)

STAGE = r"""
set -eu
R=/var/lib/stock4/root
test -x "$R/usr/bin/fio"
S=/var/tmp/s4
rm -rf $S; mkdir -p $S/deb $S/fed
pack() { # root, binary...; copies each binary + its ldd closure + the loader, dereferenced
    root=$1; dst=$2; shift 2
    for b in "$@"; do
        echo "$b"
        if [ "$root" = / ]; then ldd "$b"; else chroot "$root" ldd "$b"; fi \
            | awk '/=>/ {print $3} /^[ \t]*\/.*ld-linux/ {print $1}'
    done | sort -u | while read -r f; do
        mkdir -p "$dst$(dirname "$f")"; cp -L "$root$f" "$dst$f"
    done
}
pack "$R" $S/deb /usr/bin/fio /usr/bin/iperf3 /usr/bin/sha256sum /usr/bin/head
pack / $S/fed /usr/bin/7z /usr/bin/sha256sum /usr/bin/head
tar -C $S -cf - .
"""

INIT = r"""#!/bin/sh
export PATH=/sbin:/bin:/usr/sbin:/usr/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || mdev -s
mkdir -p /tmp
L=/tmp/awto-stock4-diag.txt
: > $L
say() {
    M="$(cut -d' ' -f1 /proc/uptime)s $*"
    echo "$M" >> $L
    echo "$M" | nc -w 2 @LOGHOST@ @PORT@ 2>/dev/null
}
for m in ui-hdd-pwrctl al_nand; do
    ( modprobe $m 2>>$L; echo "modprobe $m rc=$?" >> $L ) &
done
sleep 5
NIC=
for n in /sys/class/net/*; do
    [ "$(cat $n/address 2>/dev/null)" = "@MAC@" ] && NIC=${n##*/}
done
if [ -n "$NIC" ]; then
    ifconfig $NIC @IP@ netmask 255.255.255.0 up
    c=0
    while [ "$(cat /sys/class/net/$NIC/carrier 2>/dev/null)" != 1 ] && [ $c -lt @LINK_WAIT@ ]; do
        sleep 1
        c=$((c+1))
    done
fi
say "ram-bench: kernel $(uname -r) nic=${NIC:-NONE} carrier=$(cat /sys/class/net/$NIC/carrier 2>/dev/null) cpus=$(grep -c ^processor /proc/cpuinfo)"
for r in deb fed; do mkdir -p /s4/$r/dev /s4/$r/proc; mount --bind /dev /s4/$r/dev; mount -t proc proc /s4/$r/proc; done
c=0
while [ -z "$(ls /sys/block | grep '^sd')" ] && [ $c -lt @DISK_WAIT@ ]; do sleep 1; c=$((c+1)); done
sleep 3
say "disks: $(grep -E ' sd[a-z]$' /proc/partitions | tr -s ' ' | tr '\n' ';')"
for b in /sys/block/sd?; do
    d=${b##*/}
    say "fio $d seq1M qd16: $(chroot /s4/deb fio --name=s --filename=/dev/$d --readonly --direct=1 --ioengine=libaio --rw=read --bs=1M --iodepth=16 --runtime=8 --time_based --output-format=terse 2>&1 | tail -1 | cut -d';' -f7,8)"
    say "fio $d rand4k qd32: $(chroot /s4/deb fio --name=r --filename=/dev/$d --readonly --direct=1 --ioengine=libaio --rw=randread --bs=4k --iodepth=32 --runtime=8 --time_based --output-format=terse 2>&1 | tail -1 | cut -d';' -f7,8)"
done
if [ -n "$NIC" ]; then
    say "ping: $(ping -c2 -W2 @LOGHOST@ 2>&1 | tail -2 | tr '\n' ' ')"
    for a in "" "-P 4" "-R" "-P 4 -R"; do
        say "iperf3 $a: $(chroot /s4/deb iperf3 -c @LOGHOST@ -t 8 $a 2>&1 | grep -E 'sender|receiver|error' | tail -2 | tr '\n' ' ')"
    done
fi
say "sha256 4x1GiB start"
for i in 1 2 3 4; do ( head -c 1G /dev/zero | chroot /s4/deb /usr/bin/sha256sum >/dev/null 2>&1 ) & done
wait
say "sha256 4x1GiB end"
say "7z start"
say "7z: $(chroot /s4/fed /usr/bin/7z b 1 2>&1 | grep -E '^(Avr|Tot):' | tr '\n' ' ')"
say "clocks: $(grep -E 'cpu MHz|BogoMIPS' /proc/cpuinfo | head -2 | tr '\n' ' ') $(dmesg | grep -i -E 'pll|ddr|freq' | head -6 | tr '\n' ';')"
{ echo "--- dmesg"; dmesg; echo "--- cpuinfo"; cat /proc/cpuinfo; } 2>&1 | nc -w 5 @LOGHOST@ @PORT@ 2>/dev/null
sync
echo b > /proc/sysrq-trigger
reboot -f
"""

LINK_WAIT_S = 20  # 10G link-up ~4 s on 7.4; 5x
DISK_WAIT_S = 30  # SATA up ~1 s on 7.4; 30x


def init_script() -> str:
    return (
        INIT.replace("@LOGHOST@", detect_server_ip())
        .replace("@PORT@", str(sbi.LOG_PORT))
        .replace("@MAC@", _box.MAC_10G)
        .replace("@IP@", WOOMERA_DATA_IP)
        .replace("@LINK_WAIT@", str(LINK_WAIT_S))
        .replace("@DISK_WAIT@", str(DISK_WAIT_S))
    )


def build() -> int:
    ip = _box.require()
    OUT.mkdir(parents=True, exist_ok=True)
    tar = OUT / "s4.tar"
    with tar.open("wb") as f:
        subprocess.run(
            _box.ssh_argv(ip, cmd=["bash", "-s"], batch=True),
            input=STAGE.encode(),
            stdout=f,
            check=True,
            timeout=SSH_TIMEOUT_S,
        )
    tree = OUT / "tree"
    subprocess.run(["rm", "-rf", str(tree)], check=True)
    tree.mkdir()
    (tree / "s4").mkdir()
    subprocess.run(["tar", "-C", str(tree / "s4"), "-xf", str(tar)], check=True)
    (tree / "init").write_text(init_script())
    (tree / "init").chmod(0o755)
    names = subprocess.run(
        ["find", ".", "-mindepth", "1"],
        cwd=tree,
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    cpio = subprocess.run(
        ["cpio", "-o", "-H", "newc", "--owner", "0:0", "--quiet"],
        cwd=tree,
        input=names.encode(),
        capture_output=True,
        text=False,
        check=True,
    ).stdout
    out = OUT / "ram-initrd.cpio.gz"
    out.write_bytes(gzip.compress(cpio, 6))
    log(f"built {out} ({out.stat().st_size >> 20} MiB)")
    return 0


def stage() -> int:
    args = [
        str(ROOT / "dev.py"),
        "boot-next",
        "stage",
        "stock4",
        "--uimage",
        str(SECTIONS / "02-kernel.bin"),
        "--dtb",
        str(LIVE_DTB),
        "--initrd",
        str(OUT / "ram-initrd.cpio.gz"),
        "--bootargs",
        BOOTARGS,
    ]
    return subprocess.run(args, check=False).returncode


def main() -> int:
    what = sys.argv[1] if len(sys.argv) > 1 else ""
    if what == "build":
        return build()
    if what == "stage":
        return stage()
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
