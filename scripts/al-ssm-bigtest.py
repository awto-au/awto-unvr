#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""#332: one >64 KiB al_ssm crypto request on the box (modules/al_ssm_bigtest/).

  ./dev.py al-ssm-bigtest [--build] [--ko PATH]

- Needs al_ssm loaded on the box; a hang needs Dan at the box (no power-cycle here).
- --build compiles against build-out-fedora-perf/kbuild into tmp/.
- Flow: scp .ko, insmod (load failure = test failure), dmesg lines, rmmod.
- Log: tmp/logs/al-ssm-bigtest.log.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _kbuild import CC_ARG, ENV

from _box import require, ssh_argv
from _repo import NPROC, REPO, TMP, kernel_build_out, make_log

log = make_log("al-ssm-bigtest")
MOD = "al_ssm_bigtest"
BUILD_DIR = TMP / MOD
# insmod blocks for the whole test; 5 sizes x 2 layouts x 2 algs x (5 s hw cap) worst case,
# kernel-side timeout fires first. On expiry: ssh killed, check the box.
INSMOD_TIMEOUT_S = 150
SSH_TIMEOUT_S = 20


def sh(cmd, timeout, **kw) -> subprocess.CompletedProcess:
    log("+ " + " ".join(str(c) for c in cmd))
    return subprocess.run(
        cmd, capture_output=True, text=True, timeout=timeout, check=False, **kw
    )


def build() -> Path:
    kout = kernel_build_out("perf") / "kbuild"  # box runs the perf kernel
    if BUILD_DIR.exists():
        shutil.rmtree(BUILD_DIR)
    shutil.copytree(REPO / "modules" / MOD, BUILD_DIR)
    r = subprocess.run(
        ["make", "-C", str(kout), f"M={BUILD_DIR}", *CC_ARG, f"-j{NPROC}", "modules"],
        env=ENV,
        capture_output=True,
        text=True,
        check=False,
    )
    log(r.stdout + r.stderr)
    ko = BUILD_DIR / f"{MOD}.ko"
    if r.returncode or not ko.exists():
        sys.exit(f"build failed (see {TMP / 'logs' / 'al-ssm-bigtest.log'})")
    return ko


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--ko", type=Path, default=BUILD_DIR / f"{MOD}.ko")
    args = ap.parse_args()
    ko = build() if args.build else args.ko
    if not ko.exists():
        sys.exit(f"{ko} missing: run with --build")

    ip = require()
    ssh = lambda cmd, t=SSH_TIMEOUT_S: sh(ssh_argv(ip, "root", cmd, batch=True), t)  # noqa: E731
    r = ssh(["lsmod"])
    if not re.search(r"^al_ssm\s", r.stdout, re.M):
        sys.exit("al_ssm not loaded on the box")
    ssh(["rmmod", MOD])  # stale copy from a previous run, ignore failure
    dest = f"root@{ip}:/tmp/{MOD}.ko"
    r = sh(
        [
            "scp",
            "-o",
            "BatchMode=yes",
            "-o",
            "StrictHostKeyChecking=no",
            "-o",
            "UserKnownHostsFile=/dev/null",
            str(ko),
            dest,
        ],
        SSH_TIMEOUT_S,
    )
    if r.returncode:
        sys.exit(f"scp failed: {r.stderr}")
    ssh(["dmesg", "-C"])
    try:
        ins = ssh(
            ["insmod", f"/tmp/{MOD}.ko", *os.environ.get("BIGTEST_ARGS", "").split()],
            INSMOD_TIMEOUT_S,
        )
    except subprocess.TimeoutExpired:
        log(f"FAIL: insmod exceeded {INSMOD_TIMEOUT_S} s; box probably hung")
        return 2
    lines = ssh(["dmesg"]).stdout.splitlines()
    mine = [ln for ln in lines if "al_ssm_bigtest" in ln]
    for ln in mine:
        log(ln)
    log(f"insmod rc={ins.returncode} {ins.stderr.strip()}")
    hung = any("HUNG" in ln for ln in mine)
    if not hung:
        ssh(["rmmod", MOD])
    ok = ins.returncode == 0 and not hung and any("ALL PASS" in ln for ln in mine)
    log("RESULT: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
