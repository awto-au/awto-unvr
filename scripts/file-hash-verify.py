#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Read-only check of the file-hash cache (#378, #390), run ON the box.

python3 file-hash-verify.py coverage ROOT          # state counts over every regular file
python3 file-hash-verify.py sample ROOT [--n 30]   # compare cached hash with sha256sum
./dev.py ssh -- "python3 - ..." is awkward: copy with scripts/console-put.py or pipe base64.
"""

from __future__ import annotations

import argparse
import json
import os
import random
import stat
import subprocess
import sys
import time

A = "user.sha256"
SKIP = {"#recycle", ".tools", ".snapshots"}
GIB = 1 << 30


def xget(p: str, n: str):
    try:
        return os.getxattr(p, n, follow_symlinks=False)
    except OSError:
        return None


def files(root: str):
    for d, dirs, names in os.walk(root):
        dirs[:] = [
            x for x in dirs if x not in SKIP and not x.startswith(".awto-hashtest-")
        ]
        for n in names:
            p = os.path.join(d, n)
            try:
                st = os.lstat(p)
            except OSError:
                continue
            if stat.S_ISREG(st.st_mode):
                yield p, st


def state(p: str, st) -> str:
    h, m, s = xget(p, A), xget(p, A + ".mtime_ns"), xget(p, A + ".size")
    if h is None or m is None or s is None:
        return "unhashed"
    if int(m) != st.st_mtime_ns or int(s) != st.st_size:
        return "stale"
    return "suspect" if xget(p, A + ".suspect") else "fresh"


def cmd_coverage(root: str) -> None:
    counts: dict[str, int] = {}
    total_b = hashed_b = 0
    n = 0
    for p, st in files(root):
        s = state(p, st)
        counts[s] = counts.get(s, 0) + 1
        n += 1
        total_b += st.st_size
        if s in ("fresh", "suspect"):
            hashed_b += st.st_size
        else:
            print(f"{s} size={st.st_size} age_s={int(time.time() - st.st_mtime)} {p}")
    print(
        json.dumps(
            {
                "root": root,
                "files": n,
                "states": counts,
                "bytes": total_b,
                "bytes_fresh": hashed_b,
            }
        )
    )


def descend(root: str, rnd: random.Random, tries: int) -> list:
    """Fresh files found by random descent (cheap on a cold cache; biased to small dirs)."""
    out: dict = {}
    for _ in range(tries):
        d = root
        while True:
            try:
                ents = [
                    e
                    for e in os.listdir(d)
                    if e not in SKIP and not e.startswith(".awto-hashtest-")
                ]
            except OSError:
                break
            if not ents:
                break
            p = os.path.join(d, rnd.choice(ents))
            try:
                st = os.lstat(p)
            except OSError:
                break
            if stat.S_ISDIR(st.st_mode):
                d = p
                continue
            if stat.S_ISREG(st.st_mode) and state(p, st) == "fresh":
                out[p] = st
            break
    return list(out.items())


def cmd_sample(root: str, n: int, seed: int) -> int:
    rnd = random.Random(seed)
    allf = descend(root, rnd, 600)
    small = [x for x in allf if x[1].st_size < 64 << 10]
    mid = [x for x in allf if 64 << 10 <= x[1].st_size < 256 << 20]
    big = [x for x in allf if 256 << 20 <= x[1].st_size < GIB]
    huge = sorted((x for x in allf if x[1].st_size >= GIB), key=lambda x: x[1].st_size)
    pick = rnd.sample(small, min(10, len(small))) + rnd.sample(mid, min(14, len(mid)))
    pick += rnd.sample(big, min(3, len(big)))
    pick += huge[:1] + (
        rnd.sample(huge[1:12], 1) if len(huge) > 2 else []
    )  # smallest >1 GiB + one near it
    pick = pick[:n]
    bad = 0
    print(f"{root}: {len(allf)} fresh files; sampling {len(pick)}")
    for p, st in pick:
        t0 = time.time()
        out = subprocess.run(
            ["nice", "-n", "19", "ionice", "-c3", "sha256sum", "--", p],
            capture_output=True,
            text=True,
        ).stdout.split()
        st2 = os.lstat(p)
        got = out[0] if out else None
        cached = xget(p, A).decode()
        meta_ok = (
            int(xget(p, A + ".mtime_ns")) == st2.st_mtime_ns
            and int(xget(p, A + ".size")) == st2.st_size
        )
        ok = got == cached and meta_ok and st2.st_mtime_ns == st.st_mtime_ns
        bad += not ok
        print(
            f"{'OK ' if ok else 'BAD'} size={st.st_size} meta_ok={meta_ok} {time.time() - t0:.1f}s {p}"
        )
        if got != cached:
            print(f"    cached={cached} actual={got}")
    print(f"mismatches: {bad}")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["coverage", "sample"])
    ap.add_argument("root")
    ap.add_argument("--n", type=int, default=30)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    if a.cmd == "coverage":
        cmd_coverage(a.root)
        return 0
    return 1 if cmd_sample(a.root, a.n, a.seed) else 0


if __name__ == "__main__":
    sys.exit(main())
