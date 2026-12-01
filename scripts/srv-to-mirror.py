#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Copy the data under the box's root /srv onto the btrfs mirror, then verify (#389 follow-up: boot-disk move).

  ./scripts/srv-to-mirror.py            # copy windows-sdc, refs, truenas-install -> /srv/mirror/samsung-srv/, then dry-run verify
  ./scripts/srv-to-mirror.py --verify   # verify only
  ./scripts/srv-to-mirror.py --src /mnt/samsung/srv [--delete-source]   # Samsung root mounted elsewhere; move = copy, verify, rm

- Source is the Samsung root (`/` or --src ROOT), not the mount points /srv/mirror, /srv/single.
- --delete-source rm -rf's the three source dirs only after a verify with zero differences, and refuses a source on the mirror's filesystem.
- Copy never deletes at the destination; verify is `rsync -an` (size + mtime), nothing written.
- Verify ignores user.sha256* xattrs: file-hash-cache.py (#378) adds them to the copied files.
- Log: tmp/logs/srv-to-mirror.log (full stream).
"""

from __future__ import annotations

import os
import select
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _net import WOOMERA_DATA_IP  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("srv-to-mirror")
DIRS = ("windows-sdc", "refs", "truenas-install")
DEST = "/srv/mirror/samsung-srv"
# rsync prints nothing while it stat()s already-copied files on the cold btrfs HDD mirror: a gap >60 s was
# measured at 09:29 on 2026-12-02 (630k files). 300 s = 5x that; on expiry the ssh is killed and logged.
STALL_S = 300
# Backstop: 344 GB at a pessimistic 50 MB/s (SATA HDD mirror, small files) = ~6900 s, x3.
BACKSTOP_S = 21000


def stream(cmd: str) -> int:
    p = subprocess.Popen(
        ["ssh", f"root@{WOOMERA_DATA_IP}", cmd],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    assert p.stdout is not None
    start = last = time.time()
    fd = p.stdout.fileno()
    while True:
        ready, _, _ = select.select([fd], [], [], 5)
        now = time.time()
        if ready:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            last = now
            log(chunk.decode(errors="replace").replace("\r", "\n").rstrip())
        elif now - last > STALL_S or now - start > BACKSTOP_S:
            p.kill()
            log(
                f"STALL/BACKSTOP: silent {now - last:.0f} s, elapsed {now - start:.0f} s: {cmd}"
            )
            return 124
    return p.wait()


def verify_cmd(srcs: str) -> str:
    """Exit 0 only when the dry run lists no difference (directory-time lines ignored)."""
    return (
        f"raw=$(rsync -anHAX -i -f'-x user.sha256*' {srcs} {DEST}/ 2>&1) || {{ echo rsync-failed; exit 2; }}; "
        "out=$(printf '%s\\n' \"$raw\" | grep -vE '^(\\.d|sending incremental file list|$)'); "
        "n=$(printf '%s' \"$out\" | grep -c .); printf '%s\\n' \"$out\" | head -40; "
        'echo "differences=$n"; [ "$n" = 0 ]'
    )


def delete_cmd(root: str) -> str:
    """rm the copied dirs under root; refuses a root on the mirror's own filesystem."""
    dirs = " ".join(f"{root}/{d}" for d in DIRS)
    return (
        f'[ "$(stat -c %d {root})" != "$(stat -c %d {DEST})" ] || {{ echo same-fs-refused; exit 3; }}; '
        f"rm -rf {dirs}; echo deleted"
    )


def main() -> int:
    argv = sys.argv[1:]
    root = argv[argv.index("--src") + 1] if "--src" in argv else "/srv"
    srcs = " ".join(f"{root}/{d}" for d in DIRS)
    if "--verify" not in argv:
        rc = stream(
            f"mkdir -p {DEST} && rsync -aHAX --info=progress2 --partial {srcs} {DEST}/"
        )
        log(f"copy rc={rc}")
        if rc:
            return rc
    rc = stream(verify_cmd(srcs))
    log(f"verify rc={rc} (0 = no differences by size+mtime; lines above = differences)")
    if rc == 0 and "--delete-source" in argv:
        rc = stream(delete_cmd(root))
        log(f"delete-source rc={rc}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
