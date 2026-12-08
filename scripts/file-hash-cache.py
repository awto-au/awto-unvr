#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Lazy SHA-256 cache in user.* xattrs on woomera's data filesystems (#378, #390).

  ./dev.py file-hash install|uninstall   # copy to the box, systemd timers per filesystem
  ./dev.py file-hash status              # heartbeat + lap progress per filesystem; exit 1 if suspects
  ./dev.py file-hash get PATH            # state of one file (path on the box); exit 0 fresh 1 unhashed 2 stale 3 suspect
  ./dev.py file-hash request PATH [--wait S]   # ask the box to rehash one file now
  python3 file-hash-cache.py scan ROOT --name NAME [--budget-s N] [--window HH:MM-HH:MM|off] [--reverify-days N]

Schema, throttling, resume cursor, re-verify and request spool: docs/file-hash-cache.md.
"""

from __future__ import annotations

import argparse
import errno
import hashlib
import json
import os
import shlex
import stat
import subprocess
import sys
import time
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
try:
    from _repo import make_log

    log = make_log("file-hash-cache")
except ImportError:  # on the box: no repo helpers

    def log(msg: str) -> None:
        print(time.strftime("%Y-%m-%dT%H:%M:%S%z"), msg, file=sys.stderr, flush=True)


A_HASH = "user.sha256"
A_MTIME = "user.sha256.mtime_ns"
A_SIZE = "user.sha256.size"
A_AT = "user.sha256.at"
A_VERIFIED = "user.sha256.verified_at"
A_SUSPECT = "user.sha256.suspect"
SKIP_DIRS = {"#recycle", ".tools", ".snapshots"}
# Files being copied in must not be read back while written; 10 min covers a long copy of one file.
SETTLE_S = 600
CHUNK = 1 << 20
# Deadline + pressure checked every 1 MiB: a starved idle-class read (<1 MB/s) still reaches the deadline gate in
# ~1 s steps; the /proc/pressure read per MiB is noise next to the read itself (#396).
GATE_BYTES = 1 << 20
# PSI "some avg10" in %: >= 1 s of every 10 s with a task stalled on I/O means someone else is using the disks.
# The scan's own stalls count too, so a lone scan settles at a low duty cycle; never slowing transfers wins.
PSI_PAUSE_ABOVE = 10.0
PSI_PATH = "/proc/pressure/io"
# Kernel refreshes PSI averages every 2 s; polling faster reads the same number.
PAUSE_POLL_S = 2.0
DEFAULT_WINDOW = "off"  # Dan 2026-12-02: hash any time; the I/O-pressure back-off keeps it out of the way
REVERIFY_DAYS = 90
# Walk checks pressure every 100 files: one /proc read is noise against 100 files' metadata I/O,
# and a cold walk still yields within seconds.
WALK_GATE_FILES = 100
SUSPECT_LIST_MAX = 50  # heartbeat list cap; the full set is in NAME.suspects.json
RESULT_TTL_S = 86400  # a result unread after a day is abandoned
STATE_DIR = Path("/var/lib/awto-filehash")
FILESYSTEMS = {"mirror": "/srv/mirror", "single": "/srv/single"}
# Timer fires 5 min after a pass ends; pass budget 10 min -> a healthy cycle is <= 15 min.
BUDGET_S = 600
TIMEOUT_S = 720  # 1.2 x budget: past the deadline a pass does at most one 1 MiB gate step + one stat
INTERVAL_S = BUDGET_S + 300
# Worst case for a request: a pass just started (<= TIMEOUT_S), then the 5 min gap, then the next pass serves it.
WAIT_MAX_S = TIMEOUT_S + 300
REQUEST_POLL_S = (
    1.0  # result files appear whole (atomic rename); 1 s polling adds <= 1 s latency
)
STALL_FACTOR = 2  # heartbeat older than 2 cycles = not running
BOX_COPY = "/usr/local/bin/file-hash-cache.py"
UNIT = "awto-filehash@"


class BudgetExpired(Exception):
    """Pass budget ran out while paused or mid-file; `read` = bytes of the file read, None if unknown."""

    read: int | None = None


# xattr access is isolated here so tests can swap in a fake store.
def xget(path: str, name: str) -> bytes | None:
    try:
        return os.getxattr(path, name, follow_symlinks=False)
    except OSError:
        return None


def xset(path: str, name: str, value: bytes) -> None:
    os.setxattr(path, name, value, follow_symlinks=False)


def xdel(path: str, name: str) -> None:
    try:
        os.removexattr(path, name, follow_symlinks=False)
    except OSError:
        pass


def read_attrs(path: str) -> dict | None:
    try:
        attrs = {
            "sha256": xget(path, A_HASH).decode(),
            "mtime_ns": int(xget(path, A_MTIME)),
            "size": int(xget(path, A_SIZE)),
            "at": int(xget(path, A_AT)),
        }
    except (AttributeError, ValueError, TypeError):
        return None
    try:
        attrs["verified_at"] = int(xget(path, A_VERIFIED))
    except (ValueError, TypeError):
        attrs["verified_at"] = attrs["at"]
    sus = xget(path, A_SUSPECT)
    attrs["suspect"] = sus.decode() if sus else None
    return attrs


def is_stale(st: os.stat_result, attrs: dict | None) -> bool:
    return (
        attrs is None
        or attrs["mtime_ns"] != st.st_mtime_ns
        or attrs["size"] != st.st_size
    )


def file_state(st: os.stat_result, attrs: dict | None) -> str:
    if attrs is None:
        return "unhashed"
    if is_stale(st, attrs):
        return "stale"
    return "suspect" if attrs["suspect"] else "fresh"


def hash_file(path: str, gate=None) -> str:
    """SHA-256 of path; gate() is called before the first chunk and every GATE_BYTES."""
    h = hashlib.sha256()
    done = 0
    next_gate = 0
    with open(path, "rb") as f:
        while True:
            if gate is not None and done >= next_gate:
                try:
                    gate()
                except BudgetExpired as e:
                    e.read = done
                    raise
                next_gate = done + GATE_BYTES
            chunk = f.read(CHUNK)
            if not chunk:
                break
            h.update(chunk)
            done += len(chunk)
            if (
                done % (32 << 20) == 0
            ):  # keep the 8 TB sequential read out of the page cache (#396)
                os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    return h.hexdigest()


def write_attrs(path: str, digest: str, st: os.stat_result, now: float) -> None:
    xdel(
        path, A_SUSPECT
    )  # first: an interrupted write must not leave it on the new stamps
    for k, v in (
        (A_HASH, digest),
        (A_MTIME, str(st.st_mtime_ns)),
        (A_SIZE, str(st.st_size)),
        (A_AT, str(int(now))),
        (A_VERIFIED, str(int(now))),
    ):
        xset(path, k, v.encode())


def read_pressure(path: str = PSI_PATH) -> float:
    """PSI 'some avg10' in %; 0.0 when PSI is unavailable (no back-off possible)."""
    try:
        with open(path) as f:
            for line in f:
                if line.startswith("some "):
                    for field in line.split():
                        if field.startswith("avg10="):
                            return float(field[6:])
    except (OSError, ValueError):
        pass
    return 0.0


def parse_window(text: str):
    """'HH:MM-HH:MM' -> (start_min, end_min) of local day; 'off' -> None."""
    if text == "off":
        return None
    try:
        a, b = text.split("-")
        out = []
        for part in (a, b):
            h, m = part.split(":")
            h, m = int(h), int(m)
            if not (0 <= h < 24 and 0 <= m < 60):
                raise ValueError
            out.append(h * 60 + m)
        return (out[0], out[1])
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"bad window {text!r}, want HH:MM-HH:MM or off"
        )


def in_window(window, lt: time.struct_time) -> bool:
    if window is None:
        return True
    start, end = window
    now = lt.tm_hour * 60 + lt.tm_min
    if start == end:
        return True
    if start < end:
        return start <= now < end
    return now >= start or now < end  # wraps midnight


def window_text(window) -> str:
    if window is None:
        return "off"
    return "%02d:%02d-%02d:%02d" % (
        window[0] // 60,
        window[0] % 60,
        window[1] // 60,
        window[1] % 60,
    )


class Throttle:
    """Pauses while other I/O is active; accounts pauses into the heartbeat."""

    def __init__(self, deadline: float, hb: dict, pressure_fn, sleep, clock):
        self.deadline = deadline
        self.hb = hb
        self.pressure_fn = pressure_fn
        self.sleep = sleep
        self.clock = clock
        self.on_poll = None  # called each pause poll (serves rehash requests)

    def __call__(self) -> None:
        if self.clock() > self.deadline:
            raise BudgetExpired()
        if self.pressure_fn() <= PSI_PAUSE_ABOVE:
            return
        self.hb["pauses"] += 1
        t0 = self.clock()
        try:
            while self.pressure_fn() > PSI_PAUSE_ABOVE:
                left = self.deadline - self.clock()
                if left <= 0:
                    raise BudgetExpired()
                if self.on_poll is not None:
                    self.on_poll()
                self.sleep(min(PAUSE_POLL_S, left))
        finally:
            self.hb["paused_s"] += int(self.clock() - t0)


def walk_key(rel: str) -> tuple:
    """Sort key matching walk() order: a dir's files (sorted) come before its subdirs (sorted)."""
    parts = rel.split(os.sep)
    return tuple((1, p) for p in parts[:-1]) + ((0, parts[-1]),)


def walk(root: str, after: str | None = None, on_error=None):
    """Non-directory entries under root in a fixed order; only those after `after` (root-relative).
    on_error() is called once per directory that cannot be listed."""
    yield from _walk(root, (), walk_key(after) if after else None, on_error)


def _walk(d: str, prefix: tuple, ck: tuple | None, on_error=None):
    files, dirs = [], []
    try:
        with os.scandir(d) as it:
            for e in it:
                try:
                    isdir = e.is_dir(follow_symlinks=False)
                except OSError:
                    isdir = False
                if not isdir:
                    files.append(e.name)
                elif e.name not in SKIP_DIRS:
                    dirs.append(e.name)
    except OSError as e:
        log(f"{d}: {e}")
        if on_error is not None:
            on_error()
        return
    for name in sorted(files):
        if ck is None or prefix + ((0, name),) > ck:
            yield os.path.join(d, name)
    for name in sorted(dirs):
        p = prefix + ((1, name),)
        sub = ck
        if ck is not None and ck[: len(p)] != p:
            if p < ck:
                continue  # whole subtree sorts before the cursor: not even listed
            sub = None
        yield from _walk(os.path.join(d, name), p, sub, on_error)


def describe(path: str, now: float | None = None) -> dict:
    """The record `get` prints and request results carry."""
    now = time.time() if now is None else now
    st = os.lstat(path)
    attrs = read_attrs(path)
    rec = {
        "path": path,
        "sha256": None,
        "state": file_state(st, attrs),
        "mtime_ns": st.st_mtime_ns,
    }
    if attrs is not None:
        rec.update(
            sha256=attrs["sha256"],
            hash_age_s=int(now - attrs["at"]),
            verified_at=attrs["verified_at"],
            verified_age_s=int(now - attrs["verified_at"]),
        )
        if attrs["suspect"]:
            rec["suspect_sha256"] = attrs["suspect"]
    return rec


def hash_and_record(path: str, gate, suspects: dict) -> str:
    """Read path and update xattrs. Returns hashed | verified | suspect | settling."""
    st = os.lstat(path)
    attrs = read_attrs(path)
    try:
        digest = hash_file(path, gate)
    except OSError as e:
        # btrfs csum failure surfaces as EIO: on a file we already hashed it is the strongest bitrot signal (#396)
        if e.errno != errno.EIO or attrs is None or is_stale(st, attrs):
            raise
        suspects[path] = {
            "path": path,
            "stored": attrs["sha256"],
            "got": "unreadable",
            "mtime_ns": st.st_mtime_ns,
            "size": st.st_size,
            "detected": int(time.time()),
        }
        log(f"SUSPECT {path}: stored {attrs['sha256']} read failed: {e}")
        return "suspect"
    st2 = os.lstat(path)
    if (
        st2.st_mtime_ns != st.st_mtime_ns
        or st2.st_size != st.st_size
        or (st2.st_dev, st2.st_ino)
        != (st.st_dev, st.st_ino)  # renamed over: other file
    ):
        return "settling"  # changed while reading: next pass
    now = time.time()
    if attrs is not None and not is_stale(st2, attrs):
        if digest == attrs["sha256"]:
            xset(path, A_VERIFIED, str(int(now)).encode())
            xdel(path, A_SUSPECT)
            suspects.pop(path, None)
            return "verified"
        # same stamps, different content: keep the stored hash as evidence
        # Record first: a failing xattr write (EROFS, ENOSPC) must not hide the mismatch.
        suspects[path] = {
            "path": path,
            "stored": attrs["sha256"],
            "got": digest,
            "mtime_ns": st2.st_mtime_ns,
            "size": st2.st_size,
            "detected": int(now),
        }
        log(
            f"SUSPECT {path}: stored {attrs['sha256']} got {digest} (mtime/size unchanged)"
        )
        xset(path, A_SUSPECT, digest.encode())
        return "suspect"
    write_attrs(path, digest, st2, now)
    suspects.pop(path, None)
    return "hashed"


def suspects_file(state_dir: Path, name: str) -> Path:
    return state_dir / f"{name}.suspects.json"


def load_suspects(state_dir: Path, name: str) -> dict:
    """Carry suspects across passes; drop those whose file is gone or changed."""
    f = suspects_file(state_dir, name)
    try:
        raw = json.loads(f.read_text())
    except (OSError, ValueError):
        return {}
    keep = {}
    for path, rec in raw.items():
        try:
            st = os.lstat(path)
        except OSError:
            continue
        if st.st_mtime_ns == rec["mtime_ns"] and st.st_size == rec["size"]:
            keep[path] = rec
    return keep


def cursor_file(state_dir: Path, name: str) -> Path:
    return state_dir / f"{name}.cursor.json"


def load_cursor(state_dir: Path, name: str, root: str) -> dict:
    """Resume point of the current lap: last path done (root-relative); None = lap start."""
    cur = {"root": root, "cursor": None, "lap_started": None, "stuck": None}
    try:
        raw = json.loads(cursor_file(state_dir, name).read_text())
    except (OSError, ValueError):
        return cur
    if isinstance(raw, dict) and raw.get("root") == root:
        cur.update({k: raw.get(k) for k in ("cursor", "lap_started", "stuck")})
    return cur


def atomic_write(path: Path, text: str) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text)
    tmp.replace(path)


def new_heartbeat(name: str, root: str, started: float, window) -> dict:
    return {
        "name": name,
        "root": root,
        "started": int(started),
        "finished": None,
        "complete": False,
        "cursor": None,
        "lap_started": None,
        "walked": 0,
        "hashed": 0,
        "fresh": 0,
        "settling": 0,
        "errors": 0,
        "skipped_long": 0,
        "interval_s": INTERVAL_S,
        "reverified": 0,
        "suspect_count": 0,
        "suspects": [],
        "pauses": 0,
        "paused_s": 0,
        "requests": 0,
        "window": window_text(window),
        "note": "",
    }


def request_dirs(state_dir: Path) -> tuple[Path, Path]:
    return state_dir / "requests", state_dir / "results"


def resolve_under(path: str, roots: dict) -> tuple[str, str]:
    """(fs name, resolved path) for a regular file under a configured root, else ValueError."""
    if not os.path.isabs(path):
        raise ValueError("path must be absolute")
    if ".." in path.split("/"):
        raise ValueError("'..' not allowed")
    real = os.path.realpath(path)
    for name, root in roots.items():
        r = os.path.realpath(root)
        if real == r or not real.startswith(r + os.sep):
            continue
        if not os.path.isfile(real):
            raise ValueError("not a regular file")
        return name, real
    raise ValueError(
        "not under a configured filesystem root (after resolving symlinks)"
    )


def process_requests(
    state_dir: Path,
    name: str,
    root: str,
    deadline: float,
    suspects: dict,
    clock=time.time,
) -> int:
    """Serve spooled rehash requests for this filesystem; stops at the budget, leaving the rest."""
    req_dir, res_dir = request_dirs(state_dir)
    served = 0
    if not req_dir.is_dir():
        return 0
    res_dir.mkdir(parents=True, exist_ok=True)
    for f in sorted(req_dir.glob("*.json")):
        if clock() > deadline:
            break
        try:
            req = json.loads(f.read_text())
            if not isinstance(req, dict):
                raise ValueError("request is not an object")
            if req.get("name") != name:
                continue
        except (OSError, ValueError):
            f.unlink(missing_ok=True)
            continue
        result = {"id": req.get("id", f.stem), "requested_path": req.get("path")}

        # Requests ignore I/O pressure (someone is waiting) but not the deadline: the pass must end before TIMEOUT_S.
        def past_deadline() -> None:
            if clock() > deadline:
                raise BudgetExpired()

        try:
            _, real = resolve_under(req["path"], {name: root})
            result["outcome"] = hash_and_record(real, past_deadline, suspects)
            result.update(describe(real))
        except BudgetExpired:
            result.update(
                state="error",
                error=f"not finished within the {int(BUDGET_S)} s pass budget",
            )
        except (ValueError, KeyError, TypeError, OSError) as e:
            result.update(state="error", error=str(e))
        atomic_write(res_dir / f"{f.stem}.json", json.dumps(result))
        f.unlink(missing_ok=True)
        served += 1
    cutoff = clock() - RESULT_TTL_S
    for r in res_dir.glob("*.json"):
        try:
            if r.stat().st_mtime < cutoff:
                r.unlink()
        except OSError:
            pass
    return served


def scan(
    root: str,
    name: str,
    budget_s: float,
    state_dir: Path = STATE_DIR,
    window=None,
    reverify_days: float = REVERIFY_DAYS,
    pressure_fn=None,
    sleep=time.sleep,
    clock=time.time,
) -> dict:
    """One pass of a lap, resumed from the cursor. Returns the heartbeat (also state_dir/NAME.json)."""
    pressure_fn = pressure_fn or read_pressure
    started = clock()
    deadline = started + budget_s
    state_dir.mkdir(parents=True, exist_ok=True)
    hb = new_heartbeat(name, root, started, window)
    suspects = load_suspects(state_dir, name)
    cur = load_cursor(state_dir, name, root)
    th = Throttle(deadline, hb, pressure_fn, sleep, clock)

    def finish() -> dict:
        hb["finished"] = int(clock())
        hb["suspect_count"] = len(suspects)
        hb["suspects"] = list(suspects.values())[:SUSPECT_LIST_MAX]
        atomic_write(suspects_file(state_dir, name), json.dumps(suspects))
        atomic_write(cursor_file(state_dir, name), json.dumps(cur))
        atomic_write(state_dir / f"{name}.json", json.dumps(hb))
        return hb

    def serve() -> None:
        hb["requests"] += process_requests(
            state_dir, name, root, deadline, suspects, clock
        )

    serve()
    th.on_poll = serve  # also while paused for I/O pressure
    if not in_window(window, time.localtime(started)):
        prev_f = state_dir / f"{name}.json"
        try:
            prev = json.loads(prev_f.read_text())
            prev.update(
                started=hb["started"],
                requests=hb["requests"],
                window=hb["window"],
                note="outside run window",
            )
            hb = prev
        except (OSError, ValueError):
            hb["note"] = "outside run window"
        return finish()

    if cur["cursor"] is None and cur["lap_started"] is None:
        cur["lap_started"] = int(started)
    hb["lap_started"] = cur["lap_started"]
    cutoff = started - reverify_days * 86400

    def visit(path: str) -> None:
        st = os.lstat(path)
        if not stat.S_ISREG(st.st_mode):
            return
        attrs = read_attrs(path)
        if not is_stale(st, attrs):
            hb["fresh"] += 1
            if path in suspects or attrs["verified_at"] >= cutoff:
                return
            outcome = hash_and_record(path, th, suspects)  # bitrot re-verify, inline
            if outcome == "verified":
                hb["reverified"] += 1
            elif outcome == "settling":
                hb["settling"] += 1
            return
        # A future mtime is not "being written" (a write would reset it to now); the pre/post stat covers a race.
        if 0 <= started - st.st_mtime < SETTLE_S:
            hb["settling"] += 1
            return
        outcome = hash_and_record(path, th, suspects)
        hb["hashed" if outcome == "hashed" else "settling"] += 1

    last = None  # last path finished this pass
    stopped = False
    for path in walk(
        root, cur["cursor"], lambda: hb.__setitem__("errors", hb["errors"] + 1)
    ):
        try:
            if clock() > deadline:
                raise BudgetExpired()
            if hb["walked"] % WALK_GATE_FILES == 0:
                serve()  # a waiting request is answered mid-pass, not at the next pass start
                th()
        except BudgetExpired:
            stopped = True
            break
        hb["walked"] += 1
        rel = os.path.relpath(path, root)
        try:
            visit(path)
        except BudgetExpired as e:
            stopped = True
            # A file that outlasts the budget twice in a row would pin the cursor: defer it a lap.
            # Expiry before its first byte (paused for I/O, budget gone at the gate) is not the file's fault.
            if e.read == 0:
                pass
            elif cur["stuck"] == rel:
                hb["skipped_long"] += 1
                log(f"{path}: unfinished in two passes, skipped until next lap")
                cur["stuck"] = None
                last = path
            else:
                cur["stuck"] = rel
            break
        except OSError as e:
            hb["errors"] += 1
            log(f"{path}: {e}")
        last = path
    if stopped:
        if last is not None:
            cur["cursor"] = os.path.relpath(last, root)
    else:
        cur.update(cursor=None, lap_started=None, stuck=None)
        hb["complete"] = True
    hb["cursor"] = cur["cursor"]
    return finish()


def describe_heartbeat(hb: dict | None, now: float) -> str:
    if hb is None:
        return "no heartbeat: never ran"
    age = now - (hb["finished"] or hb["started"])
    stalled = age > STALL_FACTOR * hb["interval_s"]
    if hb["complete"]:
        pos = "lap complete"
    else:
        pos = f"resumes after {hb.get('cursor') or '(lap start)'}"
    if hb.get("lap_started"):
        pos += f", lap started {int(now - hb['lap_started'])}s ago"
    extra = ""
    if hb.get("note"):
        extra += f" [{hb['note']}]"
    extra += (
        f"; reverified {hb.get('reverified', 0)}, "
        f"paused {hb.get('pauses', 0)}x/{hb.get('paused_s', 0)}s, requests {hb.get('requests', 0)}"
    )
    if hb.get("skipped_long"):
        extra += f"; skipped_long {hb['skipped_long']}"
    if hb.get("suspect_count"):
        extra += f"; SUSPECT {hb['suspect_count']}"
    return (
        f"{'STALLED ' if stalled else ''}last pass ended {int(age)}s ago ({pos}): "
        f"walked {hb.get('walked', 0)}, hashed {hb['hashed']}, fresh {hb['fresh']}, "
        f"settling {hb['settling']}, errors {hb['errors']}{extra}"
    )


def cmd_status_here() -> int:
    rc = 0
    for name, root in FILESYSTEMS.items():
        if not os.path.ismount(
            root
        ):  # unit is skipped by its mount condition: not a stall
            print(f"{name}: not mounted ({root})")
            continue
        f = STATE_DIR / f"{name}.json"
        hb = json.loads(f.read_text()) if f.exists() else None
        print(f"{name}: {describe_heartbeat(hb, time.time())}")
        for s in (hb or {}).get("suspects", []):
            print(f"  SUSPECT {s['path']}: stored {s['stored']} got {s['got']}")
        if hb and hb.get("suspect_count"):
            rc = 1
    return rc


GET_EXIT = {"fresh": 0, "unhashed": 1, "stale": 2, "suspect": 3}


def cmd_get_here(path: str) -> int:
    rec = describe(path)
    print(json.dumps(rec))
    return GET_EXIT[rec["state"]]


def cmd_request_here(
    path: str,
    wait_s: float,
    state_dir: Path = STATE_DIR,
    roots: dict | None = None,
    trigger=None,
    sleep=time.sleep,
) -> int:
    """Queue a rehash of one file; the next scan pass serves it before its normal walk."""
    try:
        name, real = resolve_under(path, roots or FILESYSTEMS)
    except ValueError as e:
        print(json.dumps({"path": path, "state": "error", "error": str(e)}))
        return 5
    req_dir, res_dir = request_dirs(state_dir)
    req_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    res_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    rid = uuid.uuid4().hex
    req = {"id": rid, "name": name, "path": real, "requested": int(time.time())}
    atomic_write(req_dir / f"{rid}.json", json.dumps(req))
    if trigger is None:
        trigger = trigger_pass
    trigger(name)
    if wait_s <= 0:
        print(json.dumps({"id": rid, "path": real, "state": "queued"}))
        return 0
    limit = min(wait_s, WAIT_MAX_S)
    t0 = time.time()
    res = res_dir / f"{rid}.json"
    while time.time() - t0 < limit:
        if res.exists():
            rec = json.loads(res.read_text())
            res.unlink(missing_ok=True)
            print(json.dumps(rec))
            return GET_EXIT.get(rec.get("state"), 5)
        sleep(REQUEST_POLL_S)
    log(
        f"request {rid} {real}: no result after {int(time.time() - t0)}s (limit {int(limit)}s); still queued"
    )
    print(json.dumps({"id": rid, "path": real, "state": "pending"}))
    return 4


def trigger_pass(name: str) -> None:
    """Start the oneshot now so the request is not left waiting for the timer; no-op if already running."""
    try:
        subprocess.run(
            ["systemctl", "start", "--no-block", f"{UNIT}{name}.service"],
            check=False,
            timeout=10,  # systemctl --no-block only enqueues the job, expected <1 s
        )
    except (OSError, subprocess.TimeoutExpired) as e:
        log(f"trigger {name}: {e}")


def service_text() -> str:
    return f"""# managed by scripts/file-hash-cache.py (#378)
[Unit]
Description=lazy SHA-256 xattr cache of /srv/%i
ConditionPathIsMountPoint=/srv/%i

[Service]
Type=oneshot
Nice=19
IOSchedulingClass=idle
IOWeight=1
CPUWeight=1
TimeoutStartSec={TIMEOUT_S}
StateDirectory=awto-filehash
ExecStart=/usr/bin/python3 {BOX_COPY} scan /srv/%i --name %i --budget-s {BUDGET_S}
"""


def timer_text() -> str:
    return """# managed by scripts/file-hash-cache.py (#378)
[Unit]
Description=lazy SHA-256 xattr cache of /srv/%i

[Timer]
OnBootSec=5min
OnUnitInactiveSec=5min

[Install]
WantedBy=timers.target
"""


def ssh_rc(cmd: str, timeout: float = 60) -> tuple[int, str]:
    log(f"box$ {cmd[:160]}")
    r = subprocess.run(
        [sys.executable, str(HERE / "ssh-woomera.py"), "--", cmd],
        capture_output=True,
        text=True,
        timeout=timeout,  # default: one systemctl/cp over LAN ssh, expected <3 s
    )
    out = (r.stdout + r.stderr).strip()
    if out:
        print(out)
    return r.returncode, out


def ssh(cmd: str, check: bool = True) -> str:
    rc, out = ssh_rc(cmd)
    if check and rc:
        raise SystemExit(f"remote command failed rc={rc}")
    return out


def put(path: str, text: str) -> None:
    import base64

    ssh(f"echo {base64.b64encode(text.encode()).decode()} | base64 -d > {path}")


def cmd_install() -> int:
    put(BOX_COPY, Path(__file__).read_text())
    ssh(f"chmod 0755 {BOX_COPY}")
    put(f"/etc/systemd/system/{UNIT}.service", service_text())
    put(f"/etc/systemd/system/{UNIT}.timer", timer_text())
    ssh(
        f"systemd-analyze verify /etc/systemd/system/{UNIT}.service /etc/systemd/system/{UNIT}.timer"
    )
    ssh("systemctl daemon-reload")
    for n in FILESYSTEMS:
        ssh(f"systemctl enable --now {UNIT}{n}.timer")
    return 0


def cmd_uninstall() -> int:
    for n in FILESYSTEMS:
        ssh(f"systemctl disable --now {UNIT}{n}.timer", check=False)
    ssh(
        f"rm -f /etc/systemd/system/{UNIT}.service /etc/systemd/system/{UNIT}.timer {BOX_COPY}; systemctl daemon-reload"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("install")
    sub.add_parser("uninstall")
    sub.add_parser("status")
    g = sub.add_parser("get")
    g.add_argument("path")
    r = sub.add_parser("request")
    r.add_argument("path")
    r.add_argument(
        "--wait",
        type=float,
        default=0,
        help=f"seconds to wait for the result (max {WAIT_MAX_S})",
    )
    s = sub.add_parser("scan")
    s.add_argument("root")
    s.add_argument("--name", required=True)
    s.add_argument("--budget-s", type=float, default=BUDGET_S)
    s.add_argument("--state-dir", default=str(STATE_DIR))
    s.add_argument("--window", type=parse_window, default=parse_window(DEFAULT_WINDOW))
    s.add_argument("--reverify-days", type=float, default=REVERIFY_DAYS)
    ap.add_argument(
        "--here", action="store_true", help="run status/get/request on this host"
    )
    a = ap.parse_args()
    if a.cmd == "install":
        return cmd_install()
    if a.cmd == "uninstall":
        return cmd_uninstall()
    if a.cmd == "scan":
        hb = scan(
            a.root, a.name, a.budget_s, Path(a.state_dir), a.window, a.reverify_days
        )
        log(describe_heartbeat(hb, time.time()))
        return 0
    if a.cmd == "status":
        if a.here:
            return cmd_status_here()
        return ssh_rc(f"python3 {BOX_COPY} --here status")[0]
    if a.cmd == "request":
        if a.here:
            return cmd_request_here(a.path, a.wait)
        wait = min(a.wait, WAIT_MAX_S)
        # ssh outlives the box-side wait by 30 s of connection overhead
        return ssh_rc(
            f"python3 {BOX_COPY} --here request {shlex.quote(a.path)} --wait {wait}",
            timeout=wait + 30,
        )[0]
    if a.here:
        return cmd_get_here(a.path)
    return ssh_rc(f"python3 {BOX_COPY} --here get {shlex.quote(a.path)}")[0]


if __name__ == "__main__":
    sys.exit(main())
