"""file-hash-cache review findings (#378, #390): one test per confirmed bug."""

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


def run(root, tmp_path, **kw):
    kw.setdefault("budget_s", 60)
    return fhc.scan(
        str(root), "t", state_dir=tmp_path / "s", pressure_fn=lambda: 0.0, **kw
    )


def test_suspect_recorded_even_if_xattr_write_fails(
    root, tmp_path, fake_xattrs, monkeypatch
):
    """Read-only subvolume / ENOSPC on the suspect xattr must not hide the mismatch."""
    f = mk(root, "a", b"original")
    run(root, tmp_path)
    st = os.stat(f)
    f.write_bytes(b"0riginal")
    os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns))
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(int(time.time()) - 100 * DAY).encode()

    def failing_xset(p, n, v):
        if n == fhc.A_SUSPECT:
            raise OSError(30, "Read-only file system")
        fake_xattrs[(str(p), n)] = v

    monkeypatch.setattr(fhc, "xset", failing_xset)
    hb = run(root, tmp_path)
    assert hb["suspect_count"] == 1


def test_stale_suspect_flag_not_left_on_new_stamps(
    root, tmp_path, fake_xattrs, monkeypatch
):
    """A rehash interrupted after the stamps are written must not leave an old suspect flag."""
    f = mk(root, "a", b"original")
    run(root, tmp_path)
    fake_xattrs[(str(f), fhc.A_SUSPECT)] = b"x" * 64
    f.write_bytes(b"changed content")
    os.utime(f, (time.time() - 3600,) * 2)

    def failing_xset(p, n, v):
        if n == fhc.A_VERIFIED:
            raise OSError(28, "No space left on device")
        fake_xattrs[(str(p), n)] = v

    monkeypatch.setattr(fhc, "xset", failing_xset)
    run(root, tmp_path)
    assert fhc.describe(str(f))["state"] != "suspect"


def test_malformed_request_does_not_wedge_pass(root, tmp_path):
    sd = tmp_path / "s"
    (sd / "requests").mkdir(parents=True)
    (sd / "requests" / "a.json").write_text("[]")
    (sd / "requests" / "b.json").write_text(json.dumps({"name": "t", "path": 123}))
    hb = run(root, tmp_path)
    assert hb["finished"]
    assert list((sd / "requests").glob("*.json")) == []


def test_future_mtime_is_hashed_not_settling_forever(root, tmp_path):
    f = mk(root, "future", age=-30 * DAY)  # mtime a month ahead (bad clock, camera)
    hb = run(root, tmp_path)
    assert hb["hashed"] == 1 and fhc.read_attrs(str(f)) is not None


def test_replaced_file_with_same_stamps_is_not_suspect(
    root, tmp_path, fake_xattrs, monkeypatch
):
    """Rename-over between stat and open (same size+mtime) must not read as bitrot."""
    f = mk(root, "a", b"original")
    run(root, tmp_path)
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(int(time.time()) - 100 * DAY).encode()
    orig = fhc.hash_file

    def swap_then_hash(p, g=None):
        st = os.stat(p)
        new = Path(p).with_name("new")
        new.write_bytes(b"0riginal")
        os.utime(new, ns=(st.st_atime_ns, st.st_mtime_ns))
        os.replace(new, p)
        return orig(p, g)

    monkeypatch.setattr(fhc, "hash_file", swap_then_hash)
    hb = run(root, tmp_path)
    assert hb["suspect_count"] == 0 and hb["settling"] == 1


def test_pressure_expiry_before_reading_is_not_a_stuck_file(root, tmp_path):
    """Two passes that only waited on I/O pressure must not defer a file that was never read."""
    mk(root, "a")
    now = [time.time()]
    clock = lambda: now[0]  # noqa: E731

    def tick(s):
        now[0] += 400

    for _ in range(3):
        calls = []

        def pressure():  # walk gate passes, the file's own read gate waits
            calls.append(1)
            return 0.0 if len(calls) == 1 else 99.0

        hb = fhc.scan(
            str(root),
            "t",
            300,
            tmp_path / "s",
            pressure_fn=pressure,
            sleep=tick,
            clock=clock,
        )
        assert hb["skipped_long"] == 0


def test_eio_on_reverify_is_suspect(root, tmp_path, fake_xattrs, monkeypatch):
    """btrfs csum failure (EIO) on a hashed file is flagged, not just counted (#396)."""
    f = mk(root, "a", b"original")
    run(root, tmp_path)
    fake_xattrs[(str(f), fhc.A_VERIFIED)] = str(int(time.time()) - 100 * DAY).encode()

    def eio(path, gate=None):
        raise OSError(5, "Input/output error")

    monkeypatch.setattr(fhc, "hash_file", eio)
    hb = run(root, tmp_path)
    assert hb["suspect_count"] == 1
    assert hb["suspects"][0]["got"] == "unreadable"


def test_unlistable_dir_counted_as_error(root, tmp_path, monkeypatch):
    """A directory scandir cannot list counts in errors (#396)."""
    mk(root, "a")
    (root / "d").mkdir()
    real = os.scandir

    def scandir(p):
        if str(p).endswith("/d"):
            raise PermissionError(13, "denied")
        return real(p)

    monkeypatch.setattr(os, "scandir", scandir)
    assert run(root, tmp_path)["errors"] == 1
