#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Staleness check of the file-hash cache (#378, #390), run ON the box in a scratch dir under ROOT.

  python3 file-hash-staleness.py ROOT
Per case: mutate, `file-hash-cache.py --here get`; VIOLATION = state fresh but sha256 != actual content.
Scratch dir ROOT/.awto-hashtest-<stamp>/ is removed at the end.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import time

CACHE = "/usr/local/bin/file-hash-cache.py"
viol = 0


def sha(p: str) -> str:
    return hashlib.sha256(open(p, "rb").read()).hexdigest()


def get(p: str) -> dict:
    r = subprocess.run(
        ["python3", CACHE, "--here", "get", p], capture_output=True, text=True
    )
    return json.loads(r.stdout)


def request(p: str) -> dict:
    t0 = time.time()
    r = subprocess.run(
        ["python3", CACHE, "--here", "request", p, "--wait", "120"],
        capture_output=True,
        text=True,
        timeout=150,
    )
    rec = json.loads(r.stdout.strip().splitlines()[-1])
    rec["wait_s"] = round(time.time() - t0, 1)
    return rec


def check(label: str, p: str) -> None:
    global viol
    g = get(p)
    actual = sha(p)
    bad = g["state"] == "fresh" and g["sha256"] != actual
    viol += bad
    print(
        f"{'VIOLATION' if bad else 'ok       '} {label}: state={g['state']} cached_matches_actual={g['sha256'] == actual}"
    )


def hashed(label: str, p: str) -> None:
    rec = request(p)
    ok = rec.get("state") == "fresh" and rec.get("sha256") == sha(p)
    print(
        f"{'ok       ' if ok else 'PROBLEM  '} request {label}: state={rec.get('state')} outcome={rec.get('outcome')} wait={rec['wait_s']}s"
    )


def main() -> int:
    root = sys.argv[1]
    d = os.path.join(root, ".awto-hashtest-" + time.strftime("%Y%m%d-%H%M%S"))
    os.mkdir(d)
    try:
        ref = os.path.join(d, "ref")
        # 1 in-place, same size, same mtime
        a = os.path.join(d, "a")
        open(a, "wb").write(b"A" * 4096)
        open(ref, "wb").close()
        hashed("a", a)
        subprocess.run(["touch", "-r", a, ref], check=True)
        with open(a, "r+b") as f:
            f.write(b"B")
        subprocess.run(["touch", "-r", ref, a], check=True)
        check("1 in-place same size+mtime (touch -r)", a)
        # 1b in-place same size, mtime moves
        with open(a, "r+b") as f:
            f.write(b"C")
        check("1b in-place same size, mtime changed", a)
        # 2 append
        b = os.path.join(d, "b")
        open(b, "wb").write(b"x" * 1000)
        hashed("b", b)
        with open(b, "ab") as f:
            f.write(b"y")
        check("2 append", b)
        # 3 truncate
        c = os.path.join(d, "c")
        open(c, "wb").write(b"z" * 1000)
        hashed("c", c)
        os.truncate(c, 10)
        check("3 truncate", c)
        # 3b truncate then restore size, mtime restored
        e = os.path.join(d, "e")
        open(e, "wb").write(b"q" * 1000)
        hashed("e", e)
        subprocess.run(["touch", "-r", e, ref], check=True)
        os.truncate(e, 0)
        open(e, "wb").write(b"r" * 1000)
        subprocess.run(["touch", "-r", ref, e], check=True)
        check("3b truncate+rewrite same size, mtime restored", e)
        # 4 rename-over
        t = os.path.join(d, "target")
        s = os.path.join(d, "source")
        open(t, "wb").write(b"old" * 100)
        open(s, "wb").write(b"new" * 100)
        hashed("target", t)
        os.rename(s, t)
        check("4 rename-over (different content, same size)", t)
        # 4b rename-over by a hashed file with different content
        t2, s2 = os.path.join(d, "t2"), os.path.join(d, "s2")
        open(t2, "wb").write(b"1" * 500)
        open(s2, "wb").write(b"2" * 500)
        hashed("t2", t2)
        hashed("s2", s2)
        os.rename(s2, t2)
        check("4b rename hashed file over hashed file", t2)
        # 5 hardlink
        f1, f2 = os.path.join(d, "h1"), os.path.join(d, "h2")
        open(f1, "wb").write(b"h" * 700)
        hashed("h1", f1)
        os.link(f1, f2)
        check("5 hardlink untouched (link path)", f2)
        with open(f2, "ab") as f:
            f.write(b"!")
        check("5 hardlink modified via link, check original path", f1)
        check("5 hardlink modified via link, check link path", f2)
        # 6 reflink
        r1, r2, r3 = os.path.join(d, "r1"), os.path.join(d, "r2"), os.path.join(d, "r3")
        open(r1, "wb").write(b"r" * 8192)
        hashed("r1", r1)
        subprocess.run(["cp", "--reflink=always", r1, r2], check=True)
        check("6 cp --reflink (no xattrs copied)", r2)
        subprocess.run(["cp", "--reflink=always", "--preserve=all", r1, r3], check=True)
        check(
            "6b cp --reflink --preserve=all (xattrs+mtime copied; content identical)",
            r3,
        )
        with open(r3, "ab") as f:
            f.write(b"+")
        check("6c reflink copy then append", r3)
        with open(r3, "r+b") as f:
            f.seek(0)
            f.write(b"Z")
        subprocess.run(["touch", "-r", r1, r3], check=True)
        os.truncate(r3, 8192)
        check("6d reflink copy: content edited, size+mtime forced back", r3)
    finally:
        shutil.rmtree(d)
        print("scratch removed:", not os.path.exists(d))
    print("violations:", viol)
    return 1 if viol else 0


if __name__ == "__main__":
    sys.exit(main())
