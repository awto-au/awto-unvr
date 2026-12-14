#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Get woomera back to Fedora from a UniFi OS boot with no console (#383). Stdlib only.

  python3 unifi-return-to-fedora.py install /run/ubnt   # on woomera, stick rootfs mounted at /run/ubnt
  python3 unifi-return-to-fedora.py run                 # what the unit runs inside UniFi OS
  sudo python3 scripts/unifi-return-to-fedora.py prep ROOT [--modroot DIR] [--pubkey F]
      # on the HOST, stick p2 mounted at ROOT: everything below, idempotent (re-run = no change)

- run: wait 90 s, save diagnostics to /var/log/awto-diag-*/ on the stick, then mount the SSD's Fedora root,
  rename /boot/awto/unifi -> unifi.disabled, sync, reboot.
- awto-uboot then cannot load the profile and falls back to /boot/uImage (Fedora).
- prep: return-to-fedora unit + static 10G address (systemd-networkd, MAC match, registry IP) + sshd
  (authorized key, host keys, unit enabled) + our kernel modules (--modroot = build modroot) with
  depmod and modules-load.d (mtd, ofpart, spi_nor) so the "EEPROM" MTD partition exists (#383).
- Re-stage the profile afterwards with ./dev.py boot-next stage unifi ...
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import time

SSD_PARTUUID = "1b2668e6-4506-4629-9bd0-f6f5c22f1e59"  # Fedora root on the USB Micron SSD (p2); SATA SSD wiped 2026-12-02
PROFILE = "boot/awto/unifi"
MNT = "/run/awto-ssd"
LOG = "/var/log/awto-return.log"
# SSD link-up is ~3 s after boot (dmesg ata7); 30 s bounds a slow probe, then give up and log.
WAIT_S = 30
# UniFi services restart every ~7 s; 90 s lets postgres/mongo/sfpd/unifi-core show their failure.
DIAG_DELAY_S = 90
DIAG_CMDS = {
    "dmesg": "dmesg",
    "mtd": "cat /proc/mtd",
    "lsmod": "lsmod",
    "systemd-failed": "systemctl --failed --no-pager",
    "ssh": "systemctl status ssh --no-pager -l; journalctl -u ssh --no-pager -n 40",
    "network": "ip -br a; networkctl --no-pager",
    "ubnthal": "cat /proc/ubnthal/system.info; ls -R /proc/ubnthal",
    "journal-errors": "journalctl -b -p err --no-pager -n 300",
}
UNIT = "awto-return-to-fedora.service"
SBIN = "/usr/local/sbin/unifi-return-to-fedora.py"

UNIT_TEXT = f"""[Unit]
Description=Return woomera to Fedora (#383)
After=local-fs.target systemd-udev-settle.service

[Service]
Type=oneshot
TimeoutStartSec=150
ExecStart=/usr/bin/python3 {SBIN} run

[Install]
WantedBy=multi-user.target
"""


def log(msg: str) -> None:
    with open(LOG, "a") as f:
        f.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}\n")


def diag() -> None:
    out = f"/var/log/awto-diag-{time.strftime('%Y%m%d-%H%M%S')}"
    os.makedirs(out, exist_ok=True)
    for name, cmd in DIAG_CMDS.items():
        with open(f"{out}/{name}.txt", "w") as f:
            subprocess.run(
                cmd, shell=True, stdout=f, stderr=subprocess.STDOUT, check=False
            )
    os.sync()
    log(f"diagnostics in {out}")


def run() -> int:
    time.sleep(DIAG_DELAY_S)
    diag()
    dev = f"/dev/disk/by-partuuid/{SSD_PARTUUID}"
    t0 = time.monotonic()
    while not os.path.exists(dev):
        if time.monotonic() - t0 > WAIT_S:
            log(
                f"SSD {dev} not found after {WAIT_S}s: rebooting anyway (bootonce is consumed)"
            )
            subprocess.run(["systemctl", "reboot"], check=False)
            return 1
        time.sleep(1)
    os.makedirs(MNT, exist_ok=True)
    subprocess.run(["mount", "-t", "ext4", dev, MNT], check=True)
    try:
        src = f"{MNT}/{PROFILE}"
        if not os.path.isdir(src):
            log(f"{src} absent: rebooting")
            subprocess.run(["umount", MNT], check=False)
            subprocess.run(["systemctl", "reboot"], check=False)
            return 0
        if os.path.exists(src + ".disabled"):
            shutil.rmtree(src + ".disabled")
        os.replace(src, src + ".disabled")
        os.sync()
        log(f"renamed {src} -> {src}.disabled; rebooting")
    finally:
        subprocess.run(["umount", MNT], check=False)
    subprocess.run(["systemctl", "reboot"], check=False)
    return 0


NET_FILE = "etc/systemd/network/10-awto-10g.network"
MODLOAD_FILE = "etc/modules-load.d/awto-mtd.conf"
# ofpart is not a dependency of spi_nor: without it loaded first the partitions are never created.
MODLOAD = "mtd\nofpart\nspi_nor\nmtdblock\n"  # mtdblock: ubnt-tools reads the EEPROM via /dev/mtdblockN


def put(path: str, text: str, mode: int = 0o644) -> bool:
    """Write only when different; True if changed."""
    try:
        if open(path).read() == text:
            return False
    except FileNotFoundError:
        pass
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, mode)
    return True


def want_link(
    root: str, unit: str, target_dir: str = "multi-user.target.wants"
) -> None:
    """Enable `unit` (a vendor unit under lib/systemd/system) if present and not already."""
    if not os.path.exists(f"{root}/lib/systemd/system/{unit}"):
        print(f"prep: {unit} not in the rootfs, not enabled")
        return
    d = f"{root}/etc/systemd/system/{target_dir}"
    os.makedirs(d, exist_ok=True)
    link = f"{d}/{unit}"
    if os.path.lexists(link):
        os.remove(link)  # also replaces a /dev/null mask
    os.symlink(f"/lib/systemd/system/{unit}", link)


def prep(root: str, modroot: str | None, pubkey: str) -> int:
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from _box import MAC_10G  # lazy: the on-box copy has no _box
    from _net import LAN_GATEWAY, WOOMERA_DATA_IP

    if not os.path.isfile(f"{root}/sbin/init") and not os.path.islink(
        f"{root}/sbin/init"
    ):
        print(f"FATAL: {root}/sbin/init missing: not a rootfs")
        return 1
    install(root)
    net = (
        f"[Match]\nMACAddress={MAC_10G}\n\n[Network]\n"
        f"Address={WOOMERA_DATA_IP}/24\nGateway={LAN_GATEWAY}\nDNS={LAN_GATEWAY}\n"
    )
    changed = [put(f"{root}/{NET_FILE}", net)]
    want_link(root, "systemd-networkd.service")
    want_link(root, "ssh.service")
    key = open(pubkey).read().strip() + "\n"
    ak = f"{root}/root/.ssh/authorized_keys"
    os.makedirs(f"{root}/root/.ssh", exist_ok=True)
    os.chmod(f"{root}/root/.ssh", 0o700)
    changed.append(put(ak, key, 0o600))
    os.makedirs(f"{root}/etc/ssh", exist_ok=True)
    if not [f for f in os.listdir(f"{root}/etc/ssh") if f.startswith("ssh_host_")]:
        subprocess.run(["ssh-keygen", "-A", "-f", root], check=True)
        changed.append(True)
    changed.append(put(f"{root}/{MODLOAD_FILE}", MODLOAD))
    if modroot:
        vers = os.listdir(f"{modroot}/lib/modules")
        if len(vers) != 1:
            print(
                f"FATAL: want exactly one kernel dir in {modroot}/lib/modules, got {vers}"
            )
            return 1
        ver = vers[0]
        subprocess.run(
            [
                "rsync",
                "-a",
                "--delete",
                f"{modroot}/lib/modules/{ver}/",
                f"{root}/lib/modules/{ver}/",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        subprocess.run(["depmod", "-b", root, ver], check=True)
        print(f"prep: modules {ver} synced + depmod")
    print(f"prep: ok ({sum(changed)} config files changed); rootfs {root}")
    return 0


def install(root: str) -> int:
    with open(__file__) as f:
        body = f.read()
    os.makedirs(f"{root}/usr/local/sbin", exist_ok=True)
    with open(f"{root}{SBIN}", "w") as f:
        f.write(body)
    os.chmod(f"{root}{SBIN}", 0o755)
    unit_path = f"{root}/etc/systemd/system/{UNIT}"
    if os.path.islink(unit_path):
        os.unlink(unit_path)  # a mask symlink would swallow the write
    with open(unit_path, "w") as f:
        f.write(UNIT_TEXT)
    wants = f"{root}/etc/systemd/system/multi-user.target.wants"
    os.makedirs(wants, exist_ok=True)
    link = f"{wants}/{UNIT}"
    if not os.path.lexists(link):
        os.symlink(f"/etc/systemd/system/{UNIT}", link)
    return 0


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "run":
        sys.exit(run())
    if len(sys.argv) >= 3 and sys.argv[1] == "prep":
        a = sys.argv[3:]
        opt = {k: v for k, v in zip(a[::2], a[1::2])}
        sys.exit(
            prep(
                sys.argv[2],
                opt.get("--modroot"),
                opt.get("--pubkey", os.path.expanduser("~/.ssh/id_ed25519.pub")),
            )
        )
    if len(sys.argv) >= 3 and sys.argv[1] == "install":
        sys.exit(install(sys.argv[2]))
    print(__doc__)
    sys.exit(2)
