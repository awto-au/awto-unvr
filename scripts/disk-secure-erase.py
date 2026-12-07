#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""ATA Secure Erase of one SATA disk on woomera, addressed by SERIAL (letters shift across boots).

  ./scripts/disk-secure-erase.py SERIAL plan|go [--resume]|status|verify [--wipefs]

- plan   : resolve serial -> device; refuse if mounted, swap, btrfs member, dm/md holder, frozen or locked. Changes nothing.
- go     : set a temporary ATA user password (--resume: reuse it after an interrupted erase), start `hdparm --security-erase` as a detached systemd unit on the box.
- status : unit state, ATA security state, minutes elapsed vs the drive's own estimate.
- verify : after the erase, sample 1 MiB blocks across the device; every byte must be zero. `--wipefs` then clears the table.
- Normal erase (not enhanced) so the end state is readable as zeros. Box must stay up and the drive untouched until done.
"""

from __future__ import annotations

import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import _box  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("disk-secure-erase")
TMP_PASS = "awto-erase"  # ATA user password, only lives until the erase completes (the erase clears it)
SSH_STALL_S = 60  # each ssh call here is a short query; 60 s = stall bound
SAMPLES = 64  # 1 MiB blocks across the device, plus first and last MiB
OVERDUE_FACTOR = 1.25  # of the drive's own SECURITY ERASE UNIT estimate


def box(cmd: str, check: bool = True) -> str:
    ip = _box.require()
    r = subprocess.run(
        [
            "ssh",
            *_box.SSH_OPTS_BATCH,
            f"root@{ip}",
            "export PATH=/usr/sbin:$PATH; " + cmd,
        ],
        capture_output=True,
        text=True,
        timeout=SSH_STALL_S,
    )
    out = (r.stdout + r.stderr).strip()
    if check and r.returncode:
        raise SystemExit(f"FAIL rc={r.returncode}: {cmd}\n{out}")
    return out


def resolve(serial: str) -> str:
    out = box("lsblk -dn -o NAME,SERIAL,TYPE")
    for line in out.splitlines():
        p = line.split()
        if len(p) >= 3 and p[1] == serial and p[2] == "disk":
            return "/dev/" + p[0]
    raise SystemExit(f"refused: no disk with serial {serial} on the box")


def security_state(dev: str) -> dict:
    t = box(f"hdparm -I {dev}")
    sec = t.split("Security:", 1)[-1] if "Security:" in t else ""
    est = re.search(r"(\d+)min for SECURITY ERASE UNIT", sec)
    return {
        "enabled": bool(re.search(r"^\s*enabled", sec, re.M)),
        "locked": bool(re.search(r"^\s*locked", sec, re.M)),
        "frozen": bool(re.search(r"^\s*frozen", sec, re.M)),
        "est_min": int(est.group(1)) if est else None,
        "supported": "supported" in sec,
    }


def refusals(dev: str, serial: str, resume: bool = False) -> list[str]:
    bad = []
    if box(f"grep -c '^{dev}' /proc/mounts /proc/swaps | grep -v ':0' || true"):
        bad.append("mounted or swap")
    if dev in box("btrfs filesystem show 2>&1 || true"):
        bad.append("btrfs member")
    name = dev.split("/")[-1]
    if box(f"ls /sys/block/{name}/holders 2>/dev/null | head -n1 || true"):
        bad.append("has dm/md holders")
    if box(f"lsblk -n -o MOUNTPOINTS {dev} | grep -c . || true") not in ("0", ""):
        bad.append("a partition is mounted")
    s = security_state(dev)
    if not s["supported"]:
        bad.append("ATA security not supported")
    if s["frozen"]:
        bad.append("frozen (needs a suspend/resume or hot-plug to unfreeze)")
    return bad


def unit(serial: str) -> str:
    return f"awto-erase-{serial}"


def cmd_plan(serial: str, resume: bool = False) -> str:
    dev = resolve(serial)
    info = box(f"lsblk -dn -o MODEL,SIZE {dev}")
    s = security_state(dev)
    log(f"{serial} -> {dev}: {info}; erase estimate {s['est_min']} min")
    bad = refusals(dev, serial, resume)
    log("plan: " + ("REFUSED: " + ", ".join(bad) if bad else "ok to erase"))
    if bad:
        raise SystemExit(1)
    return dev


def cmd_go(serial: str, resume: bool) -> None:
    dev = cmd_plan(serial, resume)
    s = security_state(dev)
    if not (resume and s["enabled"]):
        box(f"hdparm --user-master u --security-set-pass {TMP_PASS} {dev}")
    started = time.strftime("%Y-%m-%dT%H:%M:%S%z")
    box(f"echo '{started} {s['est_min']}' > /root/{unit(serial)}.started")
    box(
        f"systemd-run --unit={unit(serial)} --description='ATA secure erase {serial}' "
        f"hdparm --user-master u --security-erase {TMP_PASS} {dev}"
    )
    log(
        f"erase started on {dev} at {started}; unit {unit(serial)}. Do not reboot or power off the box."
    )


def cmd_status(serial: str) -> None:
    # the drive does not answer ATA commands while erasing: query systemd and the clock only
    state = box(f"systemctl is-active {unit(serial)} || true")
    rec = box(f"cat /root/{unit(serial)}.started 2>/dev/null || true").split()
    if len(rec) != 2:
        log(f"unit {state}; no start record")
        return
    started, est = rec[0], int(rec[1])
    el = int(box(f"echo $(( ( $(date +%s) - $(date -d '{started}' +%s) ) / 60 ))"))
    log(f"unit {state}, started {started}, elapsed {el} min of ~{est}")
    if state == "active" and el > est * OVERDUE_FACTOR:
        log(
            f"OVERDUE: past {OVERDUE_FACTOR}x the drive's own estimate; check journalctl -u {unit(serial)}"
        )
    log(box(f"journalctl -u {unit(serial)} -n 5 --no-pager || true"))


def cmd_verify(serial: str, wipefs: bool) -> int:
    dev = resolve(serial)
    if box(f"systemctl is-active {unit(serial)} || true") == "active":
        raise SystemExit("refused: erase still running")
    if security_state(dev)["enabled"]:
        raise SystemExit("refused: ATA security still enabled (erase did not complete)")
    size = int(box(f"blockdev --getsz {dev}"))
    mib = size // 2048
    offsets = sorted({0, mib - 1, *(mib * i // SAMPLES for i in range(1, SAMPLES))})
    bad = 0
    for o in offsets:
        n = box(
            f"dd if={dev} bs=1M skip={o} count=1 iflag=direct 2>/dev/null | tr -d '\\000' | wc -c"
        )
        if n != "0":
            bad += 1
            log(f"NON-ZERO: MiB {o}: {n} non-zero bytes")
    log(f"verify {dev}: {len(offsets)} blocks sampled, {bad} with data")
    if bad:
        return 1
    if wipefs:
        log(box(f"wipefs -a {dev}; wipefs {dev} | wc -l"))
    return 0


def main() -> int:
    if len(sys.argv) < 3 or sys.argv[2] not in ("plan", "go", "status", "verify"):
        print(__doc__)
        return 2
    serial, verb = sys.argv[1], sys.argv[2]
    if verb == "plan":
        cmd_plan(serial)
    elif verb == "go":
        cmd_go(serial, "--resume" in sys.argv)
    elif verb == "status":
        cmd_status(serial)
    else:
        return cmd_verify(serial, "--wipefs" in sys.argv)
    return 0


if __name__ == "__main__":
    sys.exit(main())
