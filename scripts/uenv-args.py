#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Add/remove kernel cmdline words in a /boot/awto/<profile>/uEnv.txt on woomera.

  ./dev.py uenv-args show [--profile usb]
  ./dev.py uenv-args add nohlt [--profile usb]
  ./dev.py uenv-args del nohlt [--profile usb]

- uEnv.txt is the one source of the profile's bootargs (`bootargs_alt=...`); takes effect next boot.
- Keeps a `.bak` of the previous file; refuses root=/awto.profile= (owned by usb-ssd.py).
"""

from __future__ import annotations

import argparse
import shlex
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _bootsel import UENV_MAX, check_profile_name, ssh  # noqa: E402

import _box  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("uenv-args")
KEY = "bootargs_alt="
# U-Boot `setenv bootargs ${bootargs_alt}`: SYS_MAXARGS 64 incl. setenv + name (usb-ssd.py MAX_WORDS).
MAX_WORDS = 62


def edit(text: str, op: str, words: list[str]) -> str:
    lines = text.splitlines()
    idx = [i for i, ln in enumerate(lines) if ln.startswith(KEY)]
    if len(idx) != 1:
        raise SystemExit(f"FATAL: expected one {KEY} line, found {len(idx)}")
    args = lines[idx[0]][len(KEY) :].split()
    for w in words:
        if w.startswith(("root=", "awto.profile=")):
            raise SystemExit(f"FATAL: {w!r} is owned by usb-ssd.py, not this tool")
        if op == "add" and w not in args:
            args.append(w)
        if op == "del":
            args = [a for a in args if a != w]
    if len(args) > MAX_WORDS:
        raise SystemExit(f"FATAL: {len(args)} words > {MAX_WORDS}")
    lines[idx[0]] = KEY + " ".join(args)
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("op", choices=("show", "add", "del"))
    ap.add_argument("words", nargs="*")
    ap.add_argument("--profile", default="usb")
    a = ap.parse_args()
    check_profile_name(a.profile)
    if a.op != "show" and not a.words:
        ap.error("add/del need at least one word")
    ip = _box.require()
    path = f"/boot/awto/{a.profile}/uEnv.txt"
    old = ssh(ip, f"cat {shlex.quote(path)}")
    log(f"{path} now: {old.strip()}")
    if a.op == "show":
        return 0
    new = edit(old, a.op, a.words)
    if new == old:
        log("no change")
        return 0
    if len(new) > UENV_MAX:
        raise SystemExit(
            f"FATAL: uEnv.txt {len(new)} B > {UENV_MAX} B U-Boot load window"
        )
    q = shlex.quote(path)
    ssh(
        ip,
        f"cp -p {q} {q}.bak && cat > {q}.new && mv {q}.new {q} && sync",
        stdin=new.encode(),
    )
    log(f"{path} next boot: {ssh(ip, f'cat {q}').strip()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
