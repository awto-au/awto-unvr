#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Copy the data under the box's root /srv onto the btrfs mirror, then verify (#389 follow-up: boot-disk move).

  ./scripts/srv-to-mirror.py            # copy windows-sdc, refs, truenas-install -> /srv/mirror/samsung-srv/, then dry-run verify
  ./scripts/srv-to-mirror.py --verify   # verify only

- Source is the Samsung root (`/`), not the mount points /srv/mirror, /srv/single.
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
# rsync --info=progress2 reports every second; 60 s of silence = hung (host-process stall rule).
STALL_S = 60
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


def main() -> int:
    verify_only = "--verify" in sys.argv
    srcs = " ".join(f"/srv/{d}" for d in DIRS)
    if not verify_only:
        rc = stream(
            f"mkdir -p {DEST} && rsync -aHAX --info=progress2 --partial {srcs} {DEST}/"
        )
        log(f"copy rc={rc}")
        if rc:
            return rc
    rc = stream(
        f"rsync -anHAX --itemize-changes -f'-x user.sha256*' {srcs} {DEST}/ | head -50; echo verify-done"
    )
    log(f"verify rc={rc} (lines above = differences; none = identical by size+mtime)")
    return rc


if __name__ == "__main__":
    sys.exit(main())
