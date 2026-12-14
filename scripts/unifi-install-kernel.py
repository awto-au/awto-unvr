#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Put a built kernel (+modules) on the UniFi stick through woomera (#383).

  ./dev.py unifi-install-kernel --variant kasan|debug|perf [--diag-delay S]

- Stick = partuuid 1b5bb944-02 (UniFi rootfs). Mounted rw on the box at /run/stick, unmounted after.
- Writes /boot/awto/unifi/{uImage,unvr.dtb} and /lib/modules/<ver> (+ depmod) on the stick.
- --diag-delay: seconds the stick's return unit waits before saving diagnostics + rebooting.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _bootsel import ssh  # noqa: E402

import _box  # noqa: E402
from _repo import kernel_build_out, make_log  # noqa: E402

log = make_log("unifi-install-kernel")
STICK = "/dev/disk/by-partuuid/1b5bb944-02"
MNT = "/run/stick"
# 165 MB over 1G ssh to a stick behind a USB2 hub (~30 MB/s): ~6 s + sync; 180 s backstop.
PUSH_TIMEOUT_S = 180


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--variant", required=True, choices=("kasan", "debug", "perf"))
    ap.add_argument("--diag-delay", type=int)
    a = ap.parse_args()
    out = kernel_build_out("" if a.variant == "debug" else a.variant)
    # Image re-wrapped to load/entry 0x02000000: a KASAN Image (~160 MB) at the default
    # 0x08000000 would run over the DTB at 0x0f000000 (docs/boot-select.md load map).
    uimage = out / "uImage-unifi-lowload"
    subprocess.run(
        [
            sys.executable,
            str(HERE / "mkuimage.py"),
            str(out / "Image"),
            str(uimage),
            "--name",
            f"unvr-{a.variant}",
            "--load",
            "0x02000000",
            "--entry",
            "0x02000000",
        ],
        check=True,
        env={**os.environ, "AWTO_ALLOW_DIRECT_SCRIPT": "1"},
    )
    dtb = next(out.glob("*.dtb"))
    vers = [p.name for p in (out / "modroot/lib/modules").iterdir()]
    if len(vers) != 1:
        raise SystemExit(f"FATAL: expected one module version in {out}, got {vers}")
    ver = vers[0]
    ip = _box.require()
    ssh(ip, f"umount {MNT} 2>/dev/null; mkdir -p {MNT} && mount {STICK} {MNT}")
    try:
        ssh(ip, f"mkdir -p {MNT}/boot/awto/unifi")
        for src, dst in ((uimage, "uImage"), (dtb, "unvr.dtb")):
            ssh(
                ip,
                f"cat > {MNT}/boot/awto/unifi/{dst}",
                stdin=src.read_bytes(),
                timeout=PUSH_TIMEOUT_S,
            )
        ssh(ip, f"rm -rf {MNT}/lib/modules/{ver}")
        tar = subprocess.run(
            ["tar", "-C", str(out / "modroot"), "-cf", "-", f"lib/modules/{ver}"],
            capture_output=True,
            check=True,
        ).stdout
        ssh(ip, f"tar -xf - -C {MNT}", stdin=tar, timeout=PUSH_TIMEOUT_S)
        ssh(ip, f"depmod -b {MNT} {ver}")
        if a.diag_delay:
            sbin = f"{MNT}/usr/local/sbin/unifi-return-to-fedora.py"
            ssh(
                ip,
                f"sed -i -E 's/^DIAG_DELAY_S = [0-9]+/DIAG_DELAY_S = {a.diag_delay}/' {sbin}",
            )
            unit = f"{MNT}/etc/systemd/system/awto-return-to-fedora.service"
            # unit start timeout must outlast the diag delay plus the SSD wait
            ssh(
                ip,
                f"sed -i -E 's/^TimeoutStartSec=[0-9]+/TimeoutStartSec={a.diag_delay + 90}/' {unit}",
            )
        log(f"{a.variant}: {uimage.name} {dtb.name} modules {ver} on the stick")
        log(
            re.sub(
                r"\s+",
                " ",
                ssh(
                    ip, f"ls -la {MNT}/boot/awto/unifi; du -sh {MNT}/lib/modules/{ver}"
                ),
            )
        )
    finally:
        ssh(ip, f"sync; umount {MNT}", timeout=PUSH_TIMEOUT_S)
    return 0


if __name__ == "__main__":
    sys.exit(main())
