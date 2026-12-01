#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Persistent I/O tuning for woomera: best practice, not gated on a benchmark win (#386).

  ./dev.py io-tune install     # copy to the box, enable awto-io-tune.service, apply once
  ./dev.py io-tune status      # print what is in force on the box
  (on the box) io-tune.py apply

- Dan 2026-11-30: these are correctness/best practice; the ledger row states the reason, not a delta.
- rx-usecs 128 on the al_eth ports: interrupt coalescing instead of one IRQ per packet.
- AHCI vectors round-robin over CPUs 0-3, second controller offset 1 (default: all effectively on CPU0); xHCI pinned to CPU 1.
- udev rule 61-awto-nonrot.rules: queue/rotational=0 for any sd disk whose IDENTIFY says SSD (USB bridges without VPD B1 report rotating).
- Not set: jumbo MTU (needs every peer and switch port at 9000; breaks the LAN otherwise).
- Rows: docs/improvements-over-stock.md.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

NICS = ("enp0s1", "enp0s2")  # al_eth 1G, 10G
RX_USECS = 128
XHCI_CPU = 1
UNIT = "awto-io-tune.service"
RULE = "/etc/udev/rules.d/61-awto-nonrot.rules"
# Some USB bridges omit SCSI VPD page B1, so sd leaves every SSD behind them rotational=1 (bfq idling, no SSD paths).
# The drive's own IDENTIFY rotation rate reaches udev as ID_ATA_ROTATION_RATE_RPM (60-persistent-storage.rules runs first).
RULE_TEXT = (
    'ACTION=="add|change", SUBSYSTEM=="block", KERNEL=="sd*[!0-9]", '
    'ENV{ID_ATA_ROTATION_RATE_RPM}=="0", ATTR{queue/rotational}="0"\n'
)
DEST = "/usr/local/sbin/awto-io-tune.py"
UNIT_TEXT = f"""[Unit]
Description=awto I/O tuning: IRQ spread + rx coalescing (#386)
After=network-pre.target sys-subsystem-net-devices-enp0s2.device
Wants=sys-subsystem-net-devices-enp0s2.device

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/bin/python3 {DEST} apply
TimeoutStartSec=30

[Install]
WantedBy=multi-user.target
"""


def irqs(pattern: str) -> list[int]:
    out = []
    for line in Path("/proc/interrupts").read_text().splitlines():
        m = re.match(r"\s*(\d+):", line)
        if m and re.search(pattern, line):
            out.append(int(m.group(1)))
    return out


def pin(irq: int, cpu: int) -> None:
    Path(f"/proc/irq/{irq}/smp_affinity_list").write_text(f"{cpu}\n")


def apply() -> int:
    rc = 0
    # Second controller offset by 1: the busy vectors are idx 0 and 2 of each, so 0/2 and 1/3.
    for off, dev in enumerate(("00:09.0", "00:08.0")):
        for i, irq in enumerate(irqs(rf"ALPINE-PCI-MSIX-0000:{dev}")):
            pin(irq, (i + off) % 4)
    for irq in irqs(r"ALPINE-PCI-MSIX-0001:01:00\.0"):
        pin(irq, XHCI_CPU)
    for nic in NICS:
        r = subprocess.run(
            ["ethtool", "-C", nic, "rx-usecs", str(RX_USECS)],
            capture_output=True,
            text=True,
        )
        print(f"{nic}: rx-usecs {RX_USECS} rc={r.returncode} {r.stderr.strip()}")
        rc |= r.returncode
    return rc


def box(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from _net import WOOMERA_DATA_IP

    return subprocess.run(["ssh", f"root@{WOOMERA_DATA_IP}", *cmd], text=True, **kw)


def install() -> int:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from _net import WOOMERA_DATA_IP

    subprocess.run(
        ["scp", "-q", __file__, f"root@{WOOMERA_DATA_IP}:{DEST}"], check=True
    )
    r = box(
        [
            f"chmod 755 {DEST}; cat > /etc/systemd/system/{UNIT}; systemctl daemon-reload; "
            f"systemctl enable {UNIT}; systemctl restart {UNIT}; systemctl is-active {UNIT}"
        ],
        input=UNIT_TEXT,
    )
    r2 = box(
        [
            f"cat > {RULE}; udevadm control --reload; "
            "udevadm trigger --action=change --subsystem-match=block"
        ],
        input=RULE_TEXT,
    )
    return r.returncode or r2.returncode


def status() -> int:
    return box(
        [
            "for n in enp0s1 enp0s2; do echo $n $(ethtool -c $n | grep '^rx-usecs:'); done; "
            "lsblk -d -o NAME,ROTA,TRAN,MODEL | grep -v zram; "
            "for i in $(grep -E 'ALPINE-PCI-MSIX-000(0:00:0[89]|1:01:00)' /proc/interrupts | cut -d: -f1); do "
            "echo irq $i cpu $(cat /proc/irq/$i/smp_affinity_list) eff $(cat /proc/irq/$i/effective_affinity_list); done; "
            f"systemctl is-enabled {UNIT}"
        ]
    ).returncode


def main() -> int:
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    if cmd == "apply":
        return apply()
    if cmd == "install":
        return install()
    if cmd == "status":
        return status()
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
