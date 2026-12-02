#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Prove al_nand's WRITE path, with a before/after check on every NAND partition (#208).

Reads are verified (scripts/verify-nand-reads.py). Writes silently no-oped:
`nandwrite` exited 0 and the readback was still 0xff, because
`ecc_write_page()` never issued SEQIN/PAGEPROG. This exercises the fix and
proves nothing else moved.

What a bare `nandwrite` does not establish, and this does:

  1. the bytes actually land     - write a random pattern, read back, sha256
  2. (informational) re-programming a programmed block. NAND reports no FAIL
                                 for identical data (NOP=4, pass status), so
                                 rc 0 is the CORRECT outcome; this cannot show
                                 that a failed write is detected (docs/nand-study.md s7)
  3. nothing else was touched    - sha256 every NAND partition before and
                                   after, and stock U-Boot must still boot
  4. the ECC bytes are right     - scripts/nand-survey.py ecc re-derives the
                                   BCH parity independently of the controller;
                                   sha256 + 0 corrected_bits only shows the
                                   controller agrees with itself

Write target is mtd1 "device_tree" ONLY: verified all-0xff, and U-Boot takes
the DTB from the NOR TOC, not from here. mtd3 is awto-uboot (the live
bootloader, #216) - its checksum is the one that must not change.

--reread-fail (#292): provoke a failed erased-page re-read on hardware.
  - erase block 0, program page 0 RAW (random data, OOB left 0xff: no valid
    parity, so BCH says uncorrectable and the erased-page check says not blank)
  - control read: ECC failure counted, data returned (not 0xff)
  - arm debugfs inject_irq_timeout=1 inject_on=reread; ECC read must FAIL
    (a #292 regression returns the page as all-0xff with rc 0)
  - next reads (erased page, linux_kernel page 0, the test page again) clean
  - erase block 0 again; all partitions back to their pre-test checksums
  Needs an al_nand.ko with /sys/kernel/debug/al_nand/ (checked before any write).

Per CLAUDE.md a flash write needs the user's explicit approval. --write is
that approval; without it this only takes checksums.

    ./scripts/nand-write-test.py                        # checksums only
    ./scripts/nand-write-test.py --write                # run the write test
    ./scripts/nand-write-test.py --reread-fail          # preflight only
    ./scripts/nand-write-test.py --reread-fail --write  # run the #292 test
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "scripts"))
os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")

from _box import require, ssh_argv  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("nand-write-test")

TARGET_LABEL = "device_tree"
PROTECTED_LABEL = "awto-uboot"
GOOD_LABEL = "linux_kernel"  # programmed with valid parity: a known-good read
DEBUGFS = "/sys/kernel/debug/al_nand"
BLOCK = 262144  # 256 KiB erase block (Micron MT29F8G08ABBCAH4)
PAGE = 4096
# mtd-utils live in /usr/sbin. pipefail: every command below that ends in
# `| tail` would otherwise report tail's exit status, so `nandwrite` failing
# looked like rc=0 and criteria [1]/[2] could not observe the one thing they test.
PATH = "set -o pipefail; export PATH=/usr/sbin:$PATH; "

# Bounds: a 256 KiB erase is ~2 ms and a block program ~tens of ms on this
# chip, so these only catch a hang. sha256 of a 1 GiB partition dominates
# everything else at ~60 s, hence the wider read bound. On expiry: the step
# is logged with its limit and the run aborts before any write.
SH_TIMEOUT_S = 180
READ_TIMEOUT_S = 600
# --reread-fail steps: one page or one block (ms on the chip, the injected
# read fails at once). Dominated by the ssh call itself, which _box bounds at
# 8 s (POLL_CALL_TIMEOUT_S); 10 s. On expiry: logged, that step FAILs.
PAGE_TIMEOUT_S = 10


def box_sh(host: str, cmd: str, timeout: int = SH_TIMEOUT_S) -> tuple[int, str]:
    try:
        r = subprocess.run(
            # One arg, not ["sh","-c",...]: ssh space-joins its command words,
            # so the remote shell would take the next word as $0 and drop it.
            ssh_argv(host, cmd=[PATH + cmd]),
            capture_output=True,
            text=True,
            check=False,
            timeout=timeout,
        )
        return r.returncode, (r.stdout + r.stderr).strip()
    except subprocess.TimeoutExpired:
        log(f"TIMEOUT after {timeout}s: {cmd[:70]}")
        return 124, ""


def partitions(host: str) -> dict[str, int]:
    """label -> mtd index, from the live /proc/mtd. Addressed by LABEL because
    the numbers moved when al_nand landed (NOR went mtd0-7 -> mtd5-12)."""
    _, raw = box_sh(host, "cat /proc/mtd")
    out = {}
    for line in raw.splitlines():
        if not line.startswith("mtd"):
            continue
        idx = line.split(":")[0].removeprefix("mtd")
        if '"' in line:
            out[line.split('"')[1]] = int(idx)
    return out


def checksums(host: str, parts: dict[str, int]) -> dict[str, str]:
    """sha256 of every NAND partition (256 KiB erasesize), via the ro node."""
    out = {}
    _, raw = box_sh(host, "cat /proc/mtd")
    nand = {
        line.split('"')[1]
        for line in raw.splitlines()
        if line.startswith("mtd") and "00040000" in line and '"' in line
    }
    for label in sorted(nand):
        idx = parts[label]
        rc, o = box_sh(
            host,
            f"dd if=/dev/mtd{idx}ro bs=1M 2>/dev/null | sha256sum | cut -c1-24",
            timeout=READ_TIMEOUT_S,
        )
        out[label] = o if rc == 0 else "READ-FAILED"
    return out


def dfs(host: str, knob: str, value: str | None = None) -> str:
    """Read, or write then read back, one al_nand debugfs knob."""
    cmd = f"cat {DEBUGFS}/{knob}"
    if value is not None:
        cmd = f"echo {value} > {DEBUGFS}/{knob} && " + cmd
    rc, out = box_sh(host, cmd, timeout=PAGE_TIMEOUT_S)
    return out.strip() if rc == 0 else f"ERR rc={rc} {out[-80:]}"


def debugfs_ready(host: str) -> bool:
    """The loaded al_nand must carry the injection knobs; disarm them."""
    got = [dfs(host, "inject_irq_timeout", "0"), dfs(host, "inject_on", "reread")]
    if got != ["0", "reread"]:
        log(f"ABORT: {DEBUGFS} knobs missing or not writable ({got}) - old al_nand.ko?")
        return False
    log(f"{DEBUGFS}: inject_irq_timeout=0 inject_on=reread (disarmed)")
    return True


def ecc_failures(host: str, idx: int) -> int:
    rc, out = box_sh(
        host, f"cat /sys/class/mtd/mtd{idx}/ecc_failures", timeout=PAGE_TIMEOUT_S
    )
    return int(out) if rc == 0 and out.strip().isdigit() else -1


def nonff(host: str, path: str) -> int:
    """Count of non-0xff bytes in a box file; -1 if unreadable."""
    rc, out = box_sh(host, f"tr -d '\\377' < {path} | wc -c", timeout=PAGE_TIMEOUT_S)
    return int(out) if rc == 0 and out.strip().isdigit() else -1


def ecc_read(host: str, idx: int, off: int, out: str) -> tuple[int, str]:
    """One page through the ECC path (no -n): nanddump's rc and its output."""
    return box_sh(
        host,
        f"nanddump -s {off} -l {PAGE} -f {out} /dev/mtd{idx} 2>&1",
        timeout=PAGE_TIMEOUT_S,
    )


def reread_fail_test(host: str, tgt: int, parts: dict[str, int]) -> tuple[bool, bool]:
    """#292 on hardware (module docstring). Returns (criteria ok, erases ok)."""
    log("--- REREAD-FAIL TEST (#292)")
    good = parts.get(GOOD_LABEL)
    _, name = box_sh(host, f"cat /sys/class/mtd/mtd{tgt}/name", timeout=PAGE_TIMEOUT_S)
    if name.strip() != TARGET_LABEL or good is None:
        log(f"ABORT: mtd{tgt} is '{name.strip()}', {GOOD_LABEL}=mtd{good}")
        return False, False
    _, oob = box_sh(
        host, f"cat /sys/class/mtd/mtd{tgt}/oobsize", timeout=PAGE_TIMEOUT_S
    )
    oobsize = int(oob) if oob.strip().isdigit() else 0
    crit = {}
    try:
        erase_rc, o = box_sh(host, f"flash_erase /dev/mtd{tgt} 0 1 2>&1")
        log(f"  erase block 0: rc={erase_rc} {o.splitlines()[-1][-60:] if o else ''}")

        # Raw program, no OOB: parity stays 0xff, which no BCH codeword matches.
        box_sh(host, f"head -c {PAGE} /dev/urandom > /tmp/rr.bin")
        rc, o = box_sh(
            host, f"nandwrite -n /dev/mtd{tgt} /tmp/rr.bin 2>&1", timeout=PAGE_TIMEOUT_S
        )
        log(f"  raw write page 0: rc={rc} {o[-70:]}")
        dump_rc, _ = box_sh(
            host,
            f"nanddump -n -o -l {PAGE} -f /tmp/rr-raw.bin /dev/mtd{tgt} >/dev/null 2>&1",
            timeout=PAGE_TIMEOUT_S,
        )
        data_rc, _ = box_sh(
            host, f"head -c {PAGE} /tmp/rr-raw.bin | cmp -s - /tmp/rr.bin"
        )
        box_sh(host, f"tail -c +{PAGE + 1} /tmp/rr-raw.bin > /tmp/rr-oob.bin")
        oob_nonff = nonff(host, "/tmp/rr-oob.bin")
        _, oob_len = box_sh(host, "wc -c < /tmp/rr-oob.bin")
        crit["r1"] = (
            erase_rc == 0
            and rc == 0
            and dump_rc == 0
            and data_rc == 0
            and oob_nonff == 0
            and oob_len.strip() == str(oobsize)
            and oobsize > 0
        )
        log(
            f"  [r1] raw page landed, OOB {oob_len.strip()}/{oobsize} B all 0xff "
            f"(BBM intact, no parity): {'PASS' if crit['r1'] else 'FAIL'}"
        )
        if not crit["r1"]:
            return False, erase_rc == 0 and restore(host, tgt)

        f0 = ecc_failures(host, tgt)
        rc, o = ecc_read(host, tgt, 0, "/tmp/rr-ecc.bin")
        f1 = ecc_failures(host, tgt)
        data = nonff(host, "/tmp/rr-ecc.bin")
        crit["r2"] = f1 == f0 + 1 and data > 0
        log(
            f"  [r2] control ECC read: uncorrectable, counted, data returned: "
            f"{'PASS' if crit['r2'] else 'FAIL'} (rc={rc}, ecc_failures {f0}->{f1}, "
            f"{data} non-0xff B) {o[-80:]}"
        )

        fired0 = dfs(host, "inject_fired")
        log(
            f"  arm: inject_on={dfs(host, 'inject_on', 'reread')} "
            f"inject_irq_timeout={dfs(host, 'inject_irq_timeout', '1')}"
        )
        box_sh(host, "rm -f /tmp/rr-inj.bin")
        rc, o = ecc_read(host, tgt, 0, "/tmp/rr-inj.bin")
        fired1, left = dfs(host, "inject_fired"), dfs(host, "inject_irq_timeout")
        f2 = ecc_failures(host, tgt)
        _, msg = box_sh(
            host, "dmesg | grep 'inject:' | tail -1", timeout=PAGE_TIMEOUT_S
        )
        fired = fired0.isdigit() and fired1.isdigit() and int(fired1) == int(fired0) + 1
        crit["r3"] = rc != 0 and fired and left == "0" and f2 == f1
        log(
            f"  [r3] injected re-read failure is a read ERROR: "
            f"{'PASS' if crit['r3'] else 'FAIL'} (nanddump rc={rc}; inject_fired "
            f"{fired0}->{fired1}, left {left}; ecc_failures {f1}->{f2})"
        )
        log(f"       nanddump: {o[-100:]}")
        log(f"       dmesg: {msg[-120:]}")
        if rc == 0 and fired:
            log(
                f"       #292 REGRESSED: failed re-read returned rc 0, "
                f"{nonff(host, '/tmp/rr-inj.bin')} non-0xff B"
            )

        dfs(host, "inject_irq_timeout", "0")
        rc_a, _ = ecc_read(host, tgt, PAGE, "/tmp/rr-next.bin")
        next_ff = nonff(host, "/tmp/rr-next.bin")
        g0 = ecc_failures(host, good)
        rc_b, _ = ecc_read(host, good, 0, "/tmp/rr-good.bin")
        g1 = ecc_failures(host, good)
        rc_c, _ = ecc_read(host, tgt, 0, "/tmp/rr-ecc2.bin")
        f3 = ecc_failures(host, tgt)
        crit["r4"] = (
            rc_a == 0
            and next_ff == 0
            and rc_b == 0
            and g1 == g0
            and rc_c == 0
            and f3 == f2 + 1
            and dfs(host, "inject_fired") == fired1
        )
        log(
            f"  [r4] no stale error after it: {'PASS' if crit['r4'] else 'FAIL'} "
            f"(erased page 1 rc={rc_a} non-0xff {next_ff}; {GOOD_LABEL} page 0 "
            f"rc={rc_b} ecc_failures {g0}->{g1}; test page again rc={rc_c} "
            f"ecc_failures {f2}->{f3})"
        )
    finally:
        dfs(host, "inject_irq_timeout", "0")
        dfs(host, "inject_on", "reread")

    restored = restore(host, tgt)
    box_sh(host, "rm -f /tmp/rr*.bin")
    return all(crit.values()), erase_rc == 0 and restored


def restore(host: str, tgt: int) -> bool:
    """Erase block 0 again and prove it raw-erased (the ECC path can't tell)."""
    rc, o = box_sh(host, f"flash_erase /dev/mtd{tgt} 0 1 2>&1")
    log(f"  restore erase: rc={rc} {o.splitlines()[-1][-60:] if o else ''}")
    dump_rc, _ = box_sh(
        host,
        f"nanddump -n -o -l {BLOCK} -f /tmp/rr-blk.bin /dev/mtd{tgt} >/dev/null 2>&1",
        timeout=PAGE_TIMEOUT_S,
    )
    left = nonff(host, "/tmp/rr-blk.bin")
    ok = rc == 0 and dump_rc == 0 and left == 0
    log(
        f"  [r5] block 0 raw all-0xff again: {'PASS' if ok else 'FAIL'} ({left} non-0xff B)"
    )
    return ok


def write_test(host: str, tgt: int) -> tuple[bool, bool]:
    """Criteria [0]-[4] of the module docstring; returns (criteria ok, erases ok)."""
    log("--- WRITE TEST")
    # No `| tail`: a pipeline returns the LAST command's status, so a failing
    # flash_erase read as success (#302).
    erase_rc, o = box_sh(host, f"flash_erase /dev/mtd{tgt} 0 1 2>&1")
    log(f"  erase: rc={erase_rc} {o.splitlines()[-1][-60:] if o else ''}")
    erase1_ok = erase_rc == 0
    log(f"  [0] erase exits 0: {'PASS' if erase1_ok else 'FAIL'}")

    box_sh(host, f"head -c {BLOCK} /dev/urandom > /tmp/pat.bin")
    _, want = box_sh(host, "sha256sum /tmp/pat.bin | cut -c1-24")

    rc, o = box_sh(host, f"nandwrite -p /dev/mtd{tgt} /tmp/pat.bin 2>&1")
    log(f"  write: rc={rc} {o[-70:]}")
    write_rc = rc

    dump_rc, _ = box_sh(
        host, f"nanddump -l {BLOCK} -f /tmp/rb.bin /dev/mtd{tgt} >/dev/null 2>&1"
    )
    if dump_rc != 0:
        log(f"  nanddump failed: rc={dump_rc}")
    _, got = box_sh(host, "sha256sum /tmp/rb.bin | cut -c1-24")
    log(f"  written  {want}")
    log(f"  readback {got}")
    crit1 = want == got and write_rc == 0 and dump_rc == 0
    log(f"  [1] bytes land, write exits 0: {'PASS' if crit1 else 'FAIL'}")

    # Identical data over a programmed page: AND of equal bits, same parity, and
    # NAND returns pass status, so rc 0 is expected. NOT an induced failure.
    rc, o = box_sh(host, f"nandwrite -p /dev/mtd{tgt} /tmp/pat.bin 2>&1")
    log(
        f"  [2] re-program identical data (info only, rc 0 expected): rc={rc} {o[-70:]}"
    )

    _, ecc = box_sh(
        host,
        f"cat /sys/class/mtd/mtd{tgt}/ecc_failures /sys/class/mtd/mtd{tgt}/corrected_bits",
    )
    crit3 = ecc.split() == ["0", "0"]
    log(
        f"  [3] ECC clean after write/read: {'PASS' if crit3 else 'FAIL'} ({ecc.split()})"
    )

    # Independent of the controller: 64 pages = the 256 KiB just written.
    surv = subprocess.run(
        [
            str(REPO / "scripts" / "nand-survey.py"),
            "ecc",
            "--label",
            TARGET_LABEL,
            "--pages",
            str(BLOCK // 4096),
        ],
        capture_output=True,
        text=True,
        check=False,
        timeout=60,
    )
    crit4 = surv.returncode == 0 and f"parity ok {BLOCK // 4096}," in surv.stdout
    log(
        f"  [4] parity matches the independent BCH model: {'PASS' if crit4 else 'FAIL'}"
    )
    log(
        f"      {surv.stdout.strip().splitlines()[-1] if surv.stdout.strip() else surv.stderr[-200:]}"
    )

    # Leave the target as we found it.
    restore_rc, o = box_sh(host, f"flash_erase /dev/mtd{tgt} 0 1 2>&1")
    log(f"  restore erase: rc={restore_rc} {o.splitlines()[-1][-60:] if o else ''}")
    box_sh(host, "rm -f /tmp/pat.bin /tmp/rb.bin")
    return crit1 and crit3 and crit4, erase1_ok and restore_rc == 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--write", action="store_true", help="USER APPROVAL for the flash write"
    )
    ap.add_argument(
        "--reread-fail",
        action="store_true",
        help="#292: injected erased-page re-read failure instead of the write test",
    )
    a = ap.parse_args()

    host = require(hint="is woomera up?")
    parts = partitions(host)
    if TARGET_LABEL not in parts:
        log(f"no '{TARGET_LABEL}' partition in /proc/mtd - is al_nand bound?")
        return 1
    tgt = parts[TARGET_LABEL]
    log(f"box {host}; target mtd{tgt} '{TARGET_LABEL}'; partitions: {parts}")
    # Disarm first: an armed knob would fail the erased-check reads below.
    if a.reread_fail and not debugfs_ready(host):
        return 1

    # The target must be erased before we touch it: writing over existing
    # content would destroy whatever is there and muddy the result.
    rc, nonff = box_sh(
        host, f"dd if=/dev/mtd{tgt}ro bs=1M 2>/dev/null | tr -d '\\377' | wc -c"
    )
    if rc != 0 or nonff.strip() != "0":
        log(f"ABORT: mtd{tgt} '{TARGET_LABEL}' is NOT erased ({nonff} non-0xff bytes)")
        return 1
    log(f"mtd{tgt} confirmed erased (0 non-0xff bytes)")

    # The check above goes through the ECC engine, which reports a page that
    # was programmed WITHOUT parity as 0xff (docs/nand-study.md s5). Raw check.
    raw = subprocess.run(
        [
            str(REPO / "scripts" / "nand-survey.py"),
            "ecc",
            "--label",
            TARGET_LABEL,
            "--pages",
            "all",
        ],
        capture_output=True,
        text=True,
        check=False,
        timeout=60,
    )
    if raw.returncode != 0 or "erased 256," not in raw.stdout:
        log(
            f"ABORT: raw check of '{TARGET_LABEL}' is not all-0xff: {raw.stdout[-200:]}"
        )
        return 1
    log(f"mtd{tgt} raw (no-ECC) check: all 256 pages erased")

    log("--- BEFORE")
    before = checksums(host, parts)
    for k, v in before.items():
        log(f"  {k:14s} {v}")

    if not a.write:
        log("checksums only. Pass --write to run the write test (needs approval).")
        return 0

    if a.reread_fail:
        crit_ok, erases_ok = reread_fail_test(host, tgt, parts)
    else:
        crit_ok, erases_ok = write_test(host, tgt)

    log("--- AFTER")
    after = checksums(host, parts)
    moved = []
    for k, v in sorted(after.items()):
        same = v == before.get(k)
        log(f"  {k:14s} {v} {'unchanged' if same else 'CHANGED'}")
        if not same and k != TARGET_LABEL:
            moved.append(k)

    if PROTECTED_LABEL in moved:
        log(
            f"*** {PROTECTED_LABEL} CHANGED - the bootloader was modified. Do not reboot."
        )
    # The erase above is the first erase of a PROGRAMMED block (the earlier
    # device_tree erase was of an already-erased one): the target must be back to
    # its pre-test checksum or erase is unproven.
    erased_back = after.get(TARGET_LABEL) == before.get(TARGET_LABEL)
    log(f"  [5] erase restored {TARGET_LABEL}: {'PASS' if erased_back else 'FAIL'}")
    log(f"  [6] both erases exited 0: {'PASS' if erases_ok else 'FAIL'}")
    ok = crit_ok and erased_back and erases_ok and not moved
    log(
        f"RESULT: {'PASS' if ok else 'FAIL'}"
        + (f" - collateral change in {moved}" if moved else "")
    )
    log("Next: reboot and confirm stock U-Boot still chainloads awto-uboot.")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
