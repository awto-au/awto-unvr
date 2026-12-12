#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""#396 box-only checks for file-hash-cache on btrfs. Runs ON the box, stdlib only:

  ssh box python3 - < scripts/file-hash-box-test.py   (installed tool: /usr/local/bin/file-hash-cache.py)

- ro-subvol: scan a read-only subvolume; expect no crash, files stay unhashed, lap reports it.
- mtime-tick: rewrite a same-size file within one clock tick; does the stamp still match (stale hash read as fresh)?
Scratch lives in /srv/mirror/.awto-test-396 (a subvolume, deleted at the end). Log: /var/tmp/file-hash-box-test.log
"""

import json
import os
import subprocess
import sys
import time

TOOL = "/usr/local/bin/file-hash-cache.py"
ROOT = "/srv/mirror/.awto-test-396"
STATE = "/var/tmp/awto-filehash-test"
LOG = "/var/tmp/file-hash-box-test.log"
SCAN_TIMEOUT_S = 60  # a few KiB of files; observed scan of tiny trees < 2 s, x30 margin for a busy box


def say(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    with open(LOG, "a") as f:
        f.write(line + "\n")


def run(*a: str, check: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(
        a, capture_output=True, text=True, timeout=SCAN_TIMEOUT_S, check=check
    )


def scan() -> subprocess.CompletedProcess:
    r = run(
        "python3",
        TOOL,
        "scan",
        ROOT,
        "--name",
        "t396",
        "--state-dir",
        STATE,
        "--window",
        "off",
        "--budget-s",
        "30",
    )
    say(
        f"scan rc={r.returncode} out={r.stdout.strip()[-300:]!r} err={r.stderr.strip()[-300:]!r}"
    )
    return r


def attrs(path: str) -> list[str]:
    try:
        return sorted(a for a in os.listxattr(path) if a.startswith("user."))
    except OSError as e:
        return [f"err:{e.errno}"]


def age(path: str, secs: int = 3600) -> None:
    t = time.time() - secs  # past SETTLE_S (600) so the scan hashes it
    os.utime(path, (t, t))


def main() -> int:
    os.makedirs(STATE, exist_ok=True)
    run("btrfs", "subvolume", "create", ROOT, check=True)
    try:
        # ---- ro-subvol
        for i in range(3):
            q = f"{ROOT}/f{i}.bin"
            with open(q, "wb") as f:
                f.write(os.urandom(4096))
            age(q)
        run("btrfs", "property", "set", "-ts", ROOT, "ro", "true", check=True)
        say("ro-subvol: subvolume set read-only")
        scan()
        say(f"ro-subvol: f0 xattrs after ro scan: {attrs(ROOT + '/f0.bin')}")
        run("btrfs", "property", "set", "-ts", ROOT, "ro", "false", check=True)
        scan()
        say(f"ro-subvol: f0 xattrs after rw scan: {attrs(ROOT + '/f0.bin')}")
        # ---- mtime tick: rapid same-size rewrites of one file, count repeated mtime_ns
        q = f"{ROOT}/tick.bin"
        n, same, last = 2000, 0, None
        for _ in range(n):
            with open(q, "wb") as f:
                f.write(b"X" * 4096)
            m = os.stat(q).st_mtime_ns
            same += m == last
            last = m
        say(
            f"mtime-tick: {same}/{n} back-to-back rewrites kept the previous mtime_ns (coarse tick if > 0)"
        )
        # one rewrite landing inside the same tick as the hashed state would keep a stale hash as fresh
        age(q)
        scan()
        say(f"mtime-tick: tick.bin xattrs after scan: {attrs(q)}")
    finally:
        run("btrfs", "property", "set", "-ts", ROOT, "ro", "false")
        r = run("btrfs", "subvolume", "delete", ROOT)
        say(f"cleanup rc={r.returncode}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
