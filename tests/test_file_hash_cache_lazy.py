"""file-hash-cache #390: throttle, run window, bitrot re-verify, rehash request spool.

xattrs go through a fake in-memory store (tmpfs xattr support varies).
"""

import hashlib
import importlib.util
import json
import os
import time
from pathlib import Path

import pytest

_spec = importlib.util.spec_from_file_location(
    "fhc", Path(__file__).resolve().parent.parent / "scripts" / "file-hash-cache.py"
)
fhc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fhc)

DAY = 86400


@pytest.fixture(autouse=True)
def fake_xattrs(monkeypatch):
    store = {}
    monkeypatch.setattr(fhc, "xget", lambda p, n: store.get((str(p), n)))
    monkeypatch.setattr(fhc, "xset", lambda p, n, v: store.__setitem__((str(p), n), v))
    monkeypatch.setattr(fhc, "xdel", lambda p, n: store.pop((str(p), n), None))
    return store


@pytest.fixture
def root(tmp_path):
    r = tmp_path / "data"
    r.mkdir()
    return r


def mk(root, name, data=b"hello", age=7200):
    f = root / name
    f.write_bytes(data)
    t = time.time() - age
    os.utime(f, (t, t))
    return f


def sha(b):
    return hashlib.sha256(b).hexdigest()


def run(root, tmp_path, **kw):
    kw.setdefault("budget_s", 60)
    return fhc.scan(
        str(root), "t", state_dir=tmp_path / "s", pressure_fn=lambda: 0.0, **kw
    )


def test_unit_has_weights():
    t = fhc.service_text()
    assert "IOWeight=1" in t and "CPUWeight=1" in t and "IOSchedulingClass=idle" in t


def test_settle_window_is_ten_minutes(root, tmp_path):
    mk(root, "young", age=300)
    mk(root, "old", age=700)
    hb = run(root, tmp_path)
    assert hb["settling"] == 1 and hb["hashed"] == 1


def test_pressure_pauses_then_resumes(root, tmp_path):
    mk(root, "a")
    levels = iter([50.0, 50.0, 50.0, 0.0])
    slept = []
    hb = fhc.scan(
        str(root),
        "t",
        60,
        tmp_path / "s",
        pressure_fn=lambda: next(levels, 0.0),
        sleep=slept.append,
    )
    assert hb["hashed"] == 1
    assert hb["pauses"] == 1 and len(slept) == 2
    assert all(0 < s <= fhc.PAUSE_POLL_S for s in slept)


def test_pause_stops_at_budget(root, tmp_path):
    mk(root, "a")
    hb = fhc.scan(
        str(root),
        "t",
        0.05,
        tmp_path / "s",
        pressure_fn=lambda: 99.0,
        sleep=lambda s: time.sleep(0.03),
    )
    assert hb["hashed"] == 0 and not hb["complete"] and hb["cursor"] is None
    assert hb["pauses"] == 1


def test_read_pressure(tmp_path):
    f = tmp_path / "io"
    f.write_text(
        "some avg10=12.50 avg60=1.00 avg300=0.10 total=5\nfull avg10=1.00 avg60=0 avg300=0 total=1\n"
    )
    assert fhc.read_pressure(str(f)) == 12.5
    assert fhc.read_pressure(str(tmp_path / "missing")) == 0.0


def test_window_parse_and_wrap():
    w = fhc.parse_window("22:00-07:00")
    lt = lambda h, m=0: time.struct_time((2026, 1, 1, h, m, 0, 0, 1, -1))  # noqa: E731
    assert (
        fhc.in_window(w, lt(23))
        and fhc.in_window(w, lt(6, 59))
        and fhc.in_window(w, lt(0))
    )
    assert (
        not fhc.in_window(w, lt(7))
        and not fhc.in_window(w, lt(12))
        and not fhc.in_window(w, lt(21, 59))
    )
    assert fhc.in_window(fhc.parse_window("off"), lt(12))
    assert fhc.in_window(fhc.parse_window("09:00-17:00"), lt(9))
    with pytest.raises(Exception):
        fhc.parse_window("25:00-07:00")


def test_outside_window_exits_without_work(root, tmp_path):
    mk(root, "a")
    now = time.localtime()
    m = (now.tm_hour * 60 + now.tm_min + 120) % 1440
    window = (m, (m + 1) % 1440)
    hb = run(root, tmp_path, window=window)
    assert hb["note"] == "outside run window" and hb["hashed"] == 0
    assert fhc.read_attrs(str(root / "a")) is None
    hb = run(root, tmp_path, window=None)
    assert hb["hashed"] == 1


def test_reverify_skips_recent_and_stamps_verified_at(root, tmp_path, fake_xattrs):
    f = mk(root, "a", b"data")
    run(root, tmp_path)
    assert run(root, tmp_path)["reverified"] == 0  # verified just now
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(int(time.time()) - 100 * DAY).encode()
    first_at = fhc.read_attrs(str(f))["at"]
    hb = run(root, tmp_path, reverify_days=90)
    assert hb["reverified"] == 1
    a = fhc.read_attrs(str(f))
    assert a["verified_at"] >= int(time.time()) - 5 and a["at"] == first_at


def test_reverify_inline_in_walk_order(root, tmp_path, fake_xattrs, monkeypatch):
    files = [mk(root, n, n.encode()) for n in "ac"]
    run(root, tmp_path)
    for f in files:
        fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(
            int(time.time()) - 100 * DAY
        ).encode()
    mk(root, "b", b"b")  # unhashed, between the two due files
    order = []
    orig = fhc.hash_and_record

    def spy(path, gate, suspects):
        order.append(os.path.basename(path))
        return orig(path, gate, suspects)

    monkeypatch.setattr(fhc, "hash_and_record", spy)
    hb = run(root, tmp_path)
    assert order == ["a", "b", "c"]
    assert hb["reverified"] == 2 and hb["hashed"] == 1 and hb["fresh"] == 2


# --- resume cursor ---


class Clock:
    """Fake time for scan(): advances only when told."""

    def __init__(self):
        self.t = time.time()

    def __call__(self):
        return self.t


def _tree(root):
    """Files in several dirs; returns all walk() paths in order."""
    for d in ("a", "b", "b/x", "c"):
        (root / d).mkdir()
    for rel in ("top1", "a/f1", "a/f2", "b/f3", "b/x/f4", "b/x/f5", "c/f6", "top2"):
        mk(root, rel, rel.encode())
    return list(fhc.walk(str(root)))


def test_walk_order_and_resume_after_any_cursor(root):
    full = _tree(root)
    rels = [os.path.relpath(p, root) for p in full]
    assert rels == ["top1", "top2", "a/f1", "a/f2", "b/f3", "b/x/f4", "b/x/f5", "c/f6"]
    for i, rel in enumerate(rels):
        assert list(fhc.walk(str(root), rel)) == full[i + 1 :]
    # cursor naming a deleted file still resumes at the right place
    assert [os.path.relpath(p, root) for p in fhc.walk(str(root), "b/a_gone")] == [
        "b/f3",
        "b/x/f4",
        "b/x/f5",
        "c/f6",
    ]


def test_walk_prunes_dirs_before_cursor(root, monkeypatch):
    _tree(root)
    listed = []
    orig = os.scandir

    def spy(d):
        listed.append(os.path.relpath(d, root))
        return orig(d)

    monkeypatch.setattr(fhc.os, "scandir", spy)
    out = [os.path.relpath(p, root) for p in fhc.walk(str(root), "b/x/f4")]
    assert out == ["b/x/f5", "c/f6"]
    assert "a" not in listed and listed == [".", "b", "b/x", "c"]


def test_walk_stops_at_deadline_and_resumes(root, tmp_path, monkeypatch):
    full = _tree(root)
    clock = Clock()
    orig = fhc.hash_and_record

    def slow(path, gate, suspects):  # each hash costs 10 fake seconds
        r = orig(path, gate, suspects)
        clock.t += 10
        return r

    monkeypatch.setattr(fhc, "hash_and_record", slow)
    sd = tmp_path / "s"
    seen = []
    for _ in range(3):
        hb = fhc.scan(str(root), "t", 25, sd, pressure_fn=lambda: 0.0, clock=clock)
        seen.append((hb["hashed"], hb["cursor"], hb["complete"]))
    assert seen == [(3, "a/f1", False), (3, "b/x/f4", False), (2, None, True)]
    assert all(fhc.read_attrs(p) for p in full)
    cur = json.loads((sd / "t.cursor.json").read_text())
    assert cur["cursor"] is None and cur["lap_started"] is None


def test_lap_wraps_and_restarts(root, tmp_path):
    _tree(root)
    clock = Clock()
    sd = tmp_path / "s"
    hb = fhc.scan(str(root), "t", 60, sd, pressure_fn=lambda: 0.0, clock=clock)
    assert hb["complete"] and hb["walked"] == 8 and hb["lap_started"] == int(clock.t)
    clock.t += 1000
    hb = fhc.scan(str(root), "t", 60, sd, pressure_fn=lambda: 0.0, clock=clock)
    assert hb["complete"] and hb["walked"] == 8 and hb["fresh"] == 8
    assert hb["lap_started"] == int(clock.t)


def test_walk_is_throttled(root, tmp_path, monkeypatch):
    for i in range(250):
        mk(root, f"f{i:03d}")
    run(root, tmp_path)  # hash everything; later passes only walk
    calls = []
    hb = fhc.scan(
        str(root), "t", 60, tmp_path / "s", pressure_fn=lambda: calls.append(1) or 0.0
    )
    assert hb["fresh"] == 250 and len(calls) == 3  # files 0, 100, 200
    # pressure rises after the first gate: walk pauses, then stops at the budget with a cursor
    clock = Clock()
    calls.clear()

    def tick(s):
        clock.t += s

    def rising():
        calls.append(1)
        return 0.0 if len(calls) == 1 else 99.0

    hb = fhc.scan(
        str(root),
        "t",
        30,
        tmp_path / "s",
        pressure_fn=rising,
        sleep=tick,
        clock=clock,
    )
    assert not hb["complete"] and hb["walked"] == 100 and hb["cursor"] == "f099"
    assert hb["pauses"] == 1 and hb["paused_s"] >= 30


def test_long_file_skipped_after_two_failed_passes(root, tmp_path, monkeypatch):
    mk(root, "a", b"a")
    mk(root, "b", b"b")
    clock = Clock()
    orig = fhc.hash_and_record

    def huge_b(path, gate, suspects):
        if path.endswith("/b"):
            clock.t += 100
            gate()  # past the deadline: raises BudgetExpired
        return orig(path, gate, suspects)

    monkeypatch.setattr(fhc, "hash_and_record", huge_b)
    sd = tmp_path / "s"
    scan = lambda: fhc.scan(  # noqa: E731
        str(root), "t", 60, sd, pressure_fn=lambda: 0.0, clock=clock
    )
    hb = scan()
    assert hb["hashed"] == 1 and hb["cursor"] == "a" and hb["skipped_long"] == 0
    hb = scan()
    assert hb["skipped_long"] == 1 and hb["cursor"] == "b" and not hb["complete"]
    hb = scan()
    assert hb["complete"] and hb["walked"] == 0


def test_older_xattrs_without_verified_at_use_at(root, tmp_path, fake_xattrs):
    f = mk(root, "a")
    run(root, tmp_path)
    del fake_xattrs[(str(f), fhc.A_VERIFIED)]
    fake_xattrs[(str(f), fhc.A_AT)] = str(int(time.time()) - 200 * DAY).encode()
    assert fhc.read_attrs(str(f))["verified_at"] == int(fake_xattrs[(str(f), fhc.A_AT)])
    assert run(root, tmp_path)["reverified"] == 1


def _rot(root, tmp_path, fake_xattrs):
    f = mk(root, "a", b"original")
    run(root, tmp_path)
    st = os.stat(f)
    f.write_bytes(b"0riginal")  # same size
    os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns))
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(int(time.time()) - 100 * DAY).encode()
    return f


def test_bitrot_is_suspect_and_hash_kept(root, tmp_path, fake_xattrs):
    f = _rot(root, tmp_path, fake_xattrs)
    hb = run(root, tmp_path)
    assert hb["suspect_count"] == 1 and hb["reverified"] == 0
    s = hb["suspects"][0]
    assert (
        s["path"] == str(f)
        and s["stored"] == sha(b"original")
        and s["got"] == sha(b"0riginal")
    )
    a = fhc.read_attrs(str(f))
    assert a["sha256"] == sha(b"original") and a["suspect"] == sha(b"0riginal")
    assert fhc.describe(str(f))["state"] == "suspect"
    # persists across passes and is not re-read every pass
    n = []
    orig = fhc.hash_file
    fhc.hash_file = lambda p, g=None: n.append(p) or orig(p, g)
    try:
        hb = run(root, tmp_path)
    finally:
        fhc.hash_file = orig
    assert hb["suspect_count"] == 1 and n == []


def test_suspect_cleared_when_file_legitimately_changes(root, tmp_path, fake_xattrs):
    f = _rot(root, tmp_path, fake_xattrs)
    run(root, tmp_path)
    f.write_bytes(b"brand new content")
    t = time.time() - 3600
    os.utime(f, (t, t))
    hb = run(root, tmp_path)
    assert hb["suspect_count"] == 0 and hb["hashed"] == 1
    assert fhc.describe(str(f))["state"] == "fresh"


def test_status_exit_nonzero_with_suspects(monkeypatch, tmp_path, capsys):
    monkeypatch.setattr(fhc, "STATE_DIR", tmp_path)
    monkeypatch.setattr(fhc, "FILESYSTEMS", {"mirror": "/m", "single": "/s"})
    monkeypatch.setattr(fhc.os.path, "ismount", lambda p: p == "/m")
    hb = fhc.new_heartbeat("mirror", "/srv/mirror", time.time(), None)
    hb.update(finished=int(time.time()), complete=True, suspect_count=1)
    hb["suspects"] = [{"path": "/x", "stored": "a", "got": "b"}]
    (tmp_path / "mirror.json").write_text(json.dumps(hb))
    assert fhc.cmd_status_here() == 1
    assert "SUSPECT /x" in capsys.readouterr().out
    hb.update(suspect_count=0, suspects=[])
    (tmp_path / "mirror.json").write_text(json.dumps(hb))
    assert fhc.cmd_status_here() == 0
    out = capsys.readouterr().out
    assert "single: not mounted (/s)" in out and "STALLED" not in out.split("single")[1]


def test_changed_during_reread_is_settling(root, tmp_path, fake_xattrs):
    f = mk(root, "a", b"data")
    run(root, tmp_path)
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(int(time.time()) - 100 * DAY).encode()
    orig = fhc.hash_file

    def touch_then_hash(p, g=None):
        d = orig(p, g)
        os.utime(p, (1, 1))
        return d

    fhc.hash_file = touch_then_hash
    try:
        hb = run(root, tmp_path)
    finally:
        fhc.hash_file = orig
    assert hb["settling"] == 1 and hb["reverified"] == 0 and hb["suspect_count"] == 0


def test_get_json_fields(root, tmp_path, fake_xattrs):
    f = mk(root, "a")
    assert fhc.describe(str(f))["state"] == "unhashed"
    run(root, tmp_path)
    d = fhc.describe(str(f))
    assert d["state"] == "fresh" and "verified_at" in d and d["sha256"] == sha(b"hello")
    f.write_bytes(b"changed!")
    assert fhc.describe(str(f))["state"] == "stale"
    assert fhc.GET_EXIT == {"fresh": 0, "unhashed": 1, "stale": 2, "suspect": 3}


# --- request spool ---


@pytest.fixture
def box(root, tmp_path):
    return {"mirror": str(root)}, tmp_path / "s"


def test_request_validation(root, tmp_path, box):
    roots, _ = box
    outside = tmp_path / "outside"
    outside.write_bytes(b"x")
    (root / "esc").symlink_to(outside)
    (root / "sub").mkdir()
    ok = mk(root, "ok")
    (root / "inside").symlink_to(ok)
    assert fhc.resolve_under(str(ok), roots) == ("mirror", str(ok.resolve()))
    assert fhc.resolve_under(str(root / "inside"), roots)[1] == str(ok.resolve())
    for bad in (
        str(root / "esc"),
        str(root / "sub"),
        str(root / "sub" / ".." / "ok"),
        "relative/path",
        str(outside),
        str(root / "missing"),
        str(root),
    ):
        with pytest.raises(ValueError):
            fhc.resolve_under(bad, roots)


def test_request_roundtrip_ignores_settle_window_and_pressure(root, tmp_path, box):
    roots, sd = box
    f = mk(root, "young", age=5)  # inside the settle window: normal walk would skip it
    rc = fhc.cmd_request_here(str(f), 0, sd, roots, trigger=lambda n: None)
    assert rc == 0 and len(list((sd / "requests").glob("*.json"))) == 1
    outside = time.localtime()
    m = (outside.tm_hour * 60 + outside.tm_min + 120) % 1440
    hb = fhc.scan(  # outside the run window and under heavy pressure
        str(root),
        "mirror",
        60,
        sd,
        window=(m, (m + 1) % 1440),
        pressure_fn=lambda: 99.0,
    )
    assert hb["requests"] == 1
    assert list((sd / "requests").glob("*.json")) == []
    (res,) = list((sd / "results").glob("*.json"))
    r = json.loads(res.read_text())
    assert (
        r["state"] == "fresh"
        and r["sha256"] == sha(b"hello")
        and r["outcome"] == "hashed"
    )


def test_request_forces_verify_of_fresh_file(root, tmp_path, box, fake_xattrs):
    roots, sd = box
    f = mk(root, "a")
    fhc.scan(str(root), "mirror", 60, sd, pressure_fn=lambda: 0.0)
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = b"1"
    fhc.cmd_request_here(str(f), 0, sd, roots, trigger=lambda n: None)
    fhc.scan(str(root), "mirror", 60, sd, pressure_fn=lambda: 0.0)
    (res,) = list((sd / "results").glob("*.json"))
    r = json.loads(res.read_text())
    assert r["outcome"] == "verified" and r["verified_at"] > 1


def test_request_left_in_spool_when_budget_spent(root, tmp_path, box):
    roots, sd = box
    f = mk(root, "a")
    fhc.cmd_request_here(str(f), 0, sd, roots, trigger=lambda n: None)
    hb = fhc.scan(str(root), "mirror", -1, sd, pressure_fn=lambda: 0.0)
    assert hb["requests"] == 0 and len(list((sd / "requests").glob("*.json"))) == 1


def test_request_cut_off_at_deadline_mid_hash(root, tmp_path, box):
    roots, sd = box
    f = mk(root, "big")
    fhc.cmd_request_here(str(f), 0, sd, roots, trigger=lambda n: None)
    times = iter([0.0])  # loop check passes; the hash gate then sees the deadline gone
    served = fhc.process_requests(
        sd, "mirror", str(root), 50.0, {}, clock=lambda: next(times, 100.0)
    )
    assert served == 1 and list((sd / "requests").glob("*.json")) == []
    (res,) = list((sd / "results").glob("*.json"))
    r = json.loads(res.read_text())
    assert r["state"] == "error" and "pass budget" in r["error"]
    assert fhc.read_attrs(str(f)) is None


def test_request_served_mid_walk_and_while_paused(root, tmp_path, box):
    roots, sd = box
    for i in range(150):
        mk(root, f"f{i:03d}")
    target = mk(root, "zz")
    fhc.scan(str(root), "mirror", 60, sd, pressure_fn=lambda: 0.0)  # all hashed
    calls = []

    def pressure():  # first gate: queue a request; second gate: busy for a while, queue another
        calls.append(1)
        if len(calls) in (1, 3):
            fhc.cmd_request_here(str(target), 0, sd, roots, trigger=lambda n: None)
        return 99.0 if 2 <= len(calls) <= 5 else 0.0

    clock = Clock()

    def tick(s):
        clock.t += s

    hb = fhc.scan(
        str(root), "mirror", 60, sd, pressure_fn=pressure, sleep=tick, clock=clock
    )
    assert hb["requests"] == 2 and list((sd / "requests").glob("*.json")) == []
    assert len(list((sd / "results").glob("*.json"))) == 2


def test_request_for_other_filesystem_left_alone(root, tmp_path, box):
    roots, sd = box
    f = mk(root, "a")
    fhc.cmd_request_here(str(f), 0, sd, roots, trigger=lambda n: None)
    other = tmp_path / "other"
    other.mkdir()
    hb = fhc.scan(str(other), "single", 60, sd, pressure_fn=lambda: 0.0)
    assert hb["requests"] == 0 and len(list((sd / "requests").glob("*.json"))) == 1


def test_request_wait_gets_result_and_times_out(root, tmp_path, box, capsys):
    roots, sd = box
    f = mk(root, "a")

    def serve(_):  # sleep hook stands in for the scan pass running meanwhile
        fhc.scan(str(root), "mirror", 60, sd, pressure_fn=lambda: 0.0)

    rc = fhc.cmd_request_here(
        str(f), 30, sd, roots, trigger=lambda n: None, sleep=serve
    )
    out = json.loads(capsys.readouterr().out.strip().splitlines()[-1])
    assert rc == 0 and out["state"] == "fresh"
    rc = fhc.cmd_request_here(
        str(f),
        0.05,
        sd,
        roots,
        trigger=lambda n: None,
        sleep=lambda s: time.sleep(0.03),
    )
    out = json.loads(capsys.readouterr().out.strip().splitlines()[-1])
    assert rc == 4 and out["state"] == "pending"


def test_request_rejects_bad_path(root, tmp_path, box, capsys):
    roots, sd = box
    rc = fhc.cmd_request_here(str(root / "nope"), 0, sd, roots, trigger=lambda n: None)
    assert rc == 5 and json.loads(capsys.readouterr().out)["state"] == "error"
