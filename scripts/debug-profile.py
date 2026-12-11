#!/usr/bin/env python3
"""Swap the booted `usb` profile to the debug/KASAN kernel and back (#414).

Usage (run publish-fedora with the same --kernel first; it syncs modules):
  AWTO_KASAN_BUILD=1 ./scripts/debug-profile.py install [--cmdline-extra '...']
  ./scripts/debug-profile.py restore
  ./scripts/debug-profile.py status

- /boot/uImage and /boot/unvr.dtb are never touched (perf stays the SSD default).
- install copies /boot/awto/usb -> /boot/awto/usb-perf once, then overwrites usb/{uImage,unvr.dtb,uEnv.txt}.
- restore copies usb-perf back over usb/. Why swap: profiles other than `usb` look on scsi (docs/boot-select.md).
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

import _box  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("debug-profile", stamped=False)
PROF = "/boot/awto/usb"
BAK = "/boot/awto/usb-perf"
# 160 KiB/CPU ring, orig_cpu dump: at 115200 baud (~11.5 KB/s) the dump takes about a minute, not an hour.
DEBUG_ARGS = (
    "ftrace_dump_on_oops=orig_cpu trace_buf_size=160k "
    "trace_event=irq:*,ipi:*,timer:*,sched:sched_switch,cpuhp:* loglevel=7"
)
SSH_T = (
    60  # one ssh round trip / scp of 20 MB over 1 GbE: expected under 10 s, 6x margin
)


def ssh(ip: str, cmd: str) -> str:
    r = subprocess.run(
        ["ssh", *_box.SSH_OPTS_BATCH, f"root@{ip}", cmd],
        capture_output=True,
        text=True,
        timeout=SSH_T,
    )
    if r.returncode:
        sys.exit(f"ssh failed rc={r.returncode}: {cmd}\n{r.stderr}")
    return r.stdout


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=["install", "restore", "status"])
    ap.add_argument("--cmdline-extra", default="")
    a = ap.parse_args()
    ip = _box.require()
    if a.what == "status":
        print(
            ssh(
                ip,
                f"sha256sum {PROF}/uImage {BAK}/uImage /boot/uImage 2>&1; cat {PROF}/uEnv.txt; uname -r",
            )
        )
        return 0
    if a.what == "restore":
        print(
            ssh(
                ip,
                f"test -f {BAK}/uImage && cp {BAK}/* {PROF}/ && sync && sha256sum {PROF}/uImage {BAK}/uImage",
            )
        )
        return 0
    from _fedora_deploy import KVER, TFTP_DIMG, TFTP_KIMG

    for p in (TFTP_KIMG, TFTP_DIMG):
        if not p.exists():
            sys.exit(f"missing {p}: run ./dev.py publish-fedora --kernel kasan")
    out = ssh(
        ip,
        f"test -d {BAK} || cp -a {PROF} {BAK}; cat {PROF}/uEnv.txt.orig 2>/dev/null; cat {BAK}/uEnv.txt",
    )
    base = [l for l in out.splitlines() if l.startswith("bootargs_alt=")][-1]
    args = base.split("=", 1)[1]
    args = f"{args} {DEBUG_ARGS} {a.cmdline_extra}".strip()
    if len(args.split()) + 1 > 62:
        sys.exit("bootargs too many words for one setenv (SYS_MAXARGS 64)")
    tmp = REPO / "tmp" / "bootsel" / "debug-uEnv.txt"
    tmp.parent.mkdir(parents=True, exist_ok=True)
    tmp.write_text(f"bootargs_alt={args}\n")
    for src, dst in ((TFTP_KIMG, "uImage"), (TFTP_DIMG, "unvr.dtb"), (tmp, "uEnv.txt")):
        subprocess.run(
            ["scp", "-q", *_box.SSH_OPTS_BATCH, str(src), f"root@{ip}:{PROF}/{dst}"],
            check=True,
            timeout=SSH_T,
        )
    print(ssh(ip, f"sync; sha256sum {PROF}/uImage; cat {PROF}/uEnv.txt"))
    log(f"installed {KVER} into {PROF}; perf kept in {BAK}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
