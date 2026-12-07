#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Resumable all-zeros fill of one disk on woomera, addressed by SERIAL; survives reboots.

  ./dev.py zero-fill SERIAL plan|go|status|verify [--wipefs]

- go     : installs this file on the box as a systemd service (enabled, Restart=on-failure, nice/idle IO); it
           resumes from a saved byte offset after any reboot or crash, clears a leftover ATA password first.
- status : offset, MB/s, ETA from the box state file. Never touches the drive.
- verify : samples 64 MiB blocks + first/last MiB must be all zero; --wipefs then clears signatures.
- Refuses mounted / swap / btrfs-member / holder disks. Plain writes at the drive's sequential rate: no faster method exists (#394 session).
"""

from __future__ import annotations

import mmap
import os
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
BLOCK = (
    64 << 20
)  # 64 MiB O_DIRECT writes: large enough to stream, small enough to checkpoint often
CHECKPOINT = (
    16  # blocks (1 GiB) between state-file writes; a reboot loses < 1 GiB (~6 s)
)
STATE_DIR = "/var/lib/awto-zero-fill"
BOX_PATH = "/usr/local/sbin/awto-zero-fill.py"
TMP_PASS = "awto-erase"
SAMPLES = 64


def unit(serial: str) -> str:
    return f"awto-zero-fill-{serial}"


def resolve_local(serial: str) -> str:
    out = subprocess.run(
        ["lsblk", "-dn", "-o", "NAME,SERIAL,TYPE"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    for line in out.splitlines():
        p = line.split()
        if len(p) >= 3 and p[1] == serial and p[2] == "disk":
            return "/dev/" + p[0]
    raise SystemExit(f"no disk with serial {serial}")


def worker(serial: str) -> int:
    """Runs on the box under systemd."""
    os.makedirs(STATE_DIR, exist_ok=True)
    state = Path(STATE_DIR) / serial
    dev = resolve_local(serial)
    sec = subprocess.run(["hdparm", "-I", dev], capture_output=True, text=True).stdout
    if re.search(r"^\s*enabled", sec.split("Security:", 1)[-1], re.M):
        # left by an interrupted ATA erase; must clear before the drive accepts writes
        subprocess.run(
            ["hdparm", "--user-master", "u", "--security-disable", TMP_PASS, dev],
            check=False,
        )

    def getsize() -> int:
        return int(
            subprocess.run(
                ["blockdev", "--getsize64", dev],
                capture_output=True,
                text=True,
                check=True,
            ).stdout
        )

    size = getsize()
    if (
        size == 0
    ):  # a drive that was locked at probe time keeps reporting 0 B until rescanned
        Path(f"/sys/block/{dev.split('/')[-1]}/device/rescan").write_text("1")
        time.sleep(
            2
        )  # rescan is async: IDENTIFY + capacity read take < 1 s on SATA; 2 s = 2x
        size = getsize()
    if size == 0:
        print(f"{dev} reports 0 bytes (still locked?)", flush=True)
        return 1
    off = int(state.read_text().split()[0]) if state.exists() else 0
    print(f"{dev} {serial}: resume at {off} of {size}", flush=True)
    buf = mmap.mmap(-1, BLOCK)  # anonymous mmap = page-aligned zeros, as O_DIRECT needs
    fd = os.open(dev, os.O_WRONLY | os.O_DIRECT)
    t0, o0, n = time.monotonic(), off, 0
    try:
        while off < size:
            w = min(BLOCK, size - off)
            if w % 4096:
                os.close(fd)
                fd = os.open(dev, os.O_WRONLY)  # unaligned tail: buffered
            if os.pwrite(fd, memoryview(buf)[:w], off) != w:
                raise OSError("short write")
            off += w
            n += 1
            if n % CHECKPOINT == 0:
                os.fsync(fd)
                state.write_text(f"{off} {size} {time.time():.0f}\n")
                print(
                    f"{off >> 30} GiB {(off - o0) / (time.monotonic() - t0) / 1e6:.0f} MB/s",
                    flush=True,
                )
        os.fsync(fd)
    finally:
        os.close(fd)
    state.write_text(f"{size} {size} {time.time():.0f} done\n")
    print("done", flush=True)
    return 0


def box(cmd: str, check: bool = True) -> str:
    import _box

    r = subprocess.run(
        [
            "ssh",
            *_box.SSH_OPTS_BATCH,
            f"root@{_box.require()}",
            "export PATH=/usr/sbin:$PATH; " + cmd,
        ],
        capture_output=True,
        text=True,
        timeout=60,  # short queries; 60 s = stall bound
    )
    out = (r.stdout + r.stderr).strip()
    if check and r.returncode:
        raise SystemExit(f"FAIL rc={r.returncode}: {cmd}\n{out}")
    return out


def guard(serial: str) -> str:
    out = box("lsblk -dn -o NAME,SERIAL,TYPE")
    dev = next(
        (
            "/dev/" + p[0]
            for p in map(str.split, out.splitlines())
            if len(p) >= 3 and p[1] == serial
        ),
        None,
    )
    if not dev:
        raise SystemExit(f"refused: no disk with serial {serial}")
    name = dev.split("/")[-1]
    bad = []
    if box(f"grep -c '^{dev}' /proc/mounts /proc/swaps | grep -v ':0' || true"):
        bad.append("mounted or swap")
    if dev in box("btrfs filesystem show 2>&1 || true"):
        bad.append("btrfs member")
    if box(f"ls /sys/block/{name}/holders 2>/dev/null | head -n1 || true"):
        bad.append("dm/md holders")
    if bad:
        raise SystemExit(f"refused {dev}: {', '.join(bad)}")
    print(f"{serial} -> {dev}: ok to zero")
    return dev


def go(serial: str) -> None:
    guard(serial)
    import _box

    subprocess.run(
        [
            "scp",
            *_box.SSH_OPTS_BATCH,
            str(Path(__file__).resolve()),
            f"root@{_box.require()}:{BOX_PATH}",
        ],
        check=True,
        timeout=60,
    )
    u = unit(serial)
    box(
        f"printf '%s\\n' '[Unit]' 'Description=Zero-fill {serial}' '[Service]' "
        f"'ExecStart=/usr/bin/python3 {BOX_PATH} --worker {serial}' 'Restart=on-failure' 'RestartSec=30' "
        f"'Nice=19' 'IOSchedulingClass=idle' '[Install]' 'WantedBy=multi-user.target' > /etc/systemd/system/{u}.service"
    )
    box(f"systemctl daemon-reload; systemctl enable --now {u}.service")
    print(f"started {u} (enabled: resumes after reboot)")


def status(serial: str) -> None:
    u = unit(serial)
    print(box(f"systemctl is-active {u} || true"))
    rec = box(f"cat {STATE_DIR}/{serial} 2>/dev/null || true").split()
    if rec:
        off, size = int(rec[0]), int(rec[1])
        print(
            f"{off / size * 100:.1f}% ({off >> 30} of {size >> 30} GiB)"
            + (" DONE" if "done" in rec else "")
        )
    print(box(f"journalctl -u {u} -n 2 --no-pager -o cat || true"))


def verify(serial: str, wipefs: bool) -> int:
    dev = guard(serial)
    if box(f"systemctl is-active {unit(serial)} || true") == "active":
        raise SystemExit("refused: fill still running")
    mib = int(box(f"blockdev --getsz {dev}")) // 2048
    offs = sorted({0, mib - 1, *(mib * i // SAMPLES for i in range(1, SAMPLES))})
    bad = 0
    for o in offs:
        if (
            box(
                f"dd if={dev} bs=1M skip={o} count=1 iflag=direct 2>/dev/null | tr -d '\\000' | wc -c"
            )
            != "0"
        ):
            bad += 1
            print(f"NON-ZERO at MiB {o}")
    print(f"verify {dev}: {len(offs)} blocks sampled, {bad} with data")
    if bad:
        return 1
    if wipefs:
        box(f"wipefs -a {dev}")
    return 0


def main() -> int:
    a = sys.argv[1:]
    if len(a) == 2 and a[0] == "--worker":
        return worker(a[1])
    if len(a) < 2 or a[1] not in ("plan", "go", "status", "verify"):
        print(__doc__)
        return 2
    if a[1] == "plan":
        guard(a[0])
    elif a[1] == "go":
        go(a[0])
    elif a[1] == "status":
        status(a[0])
    else:
        return verify(a[0], "--wipefs" in a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
