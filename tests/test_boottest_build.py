# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""tools/boottest: uImage packer is well-formed; full build runs when the cross gcc exists.

Run: pytest tests/test_boottest_build.py -q
"""

from __future__ import annotations

import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "scripts"))
os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")


def _load():
    spec = importlib.util.spec_from_file_location(
        "build_boottest", REPO / "scripts" / "build-boottest.py"
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_uimage_header():
    m = _load()
    blob = m.uimage(b"abcd" * 10, "boottest", 17, 1)
    magic, hcrc, _t, size, load, ep, dcrc = struct.unpack(">IIIIIII", blob[:28])
    assert magic == 0x27051956
    assert zlib.crc32(blob[:4] + b"\0" * 4 + blob[8:64]) & 0xFFFFFFFF == hcrc
    assert (size, load, ep) == (40, m.LOAD, m.LOAD)
    assert zlib.crc32(blob[64:]) & 0xFFFFFFFF == dcrc
    assert blob[28:32] == bytes([17, 22, 1, 0])


@pytest.mark.skipif(not shutil.which("aarch64-linux-gnu-gcc"), reason="no cross gcc")
def test_full_build_fast_params():
    r = subprocess.run(
        [
            sys.executable,
            str(REPO / "scripts" / "build-boottest.py"),
            "--param",
            "S1_ITERS=1000",
            "--param",
            "S1N_ITERS=100",
            "--param",
            "S6_S1_ITERS=100",
            "--param",
            "S4_FP_ITERS=100",
            "--param",
            "S4_VEC_ITERS=1000",
        ],
        capture_output=True,
        text=True,
        env={**os.environ, "AWTO_ALLOW_DIRECT_SCRIPT": "1"},
        timeout=240,
    )
    assert r.returncode == 0, r.stdout + r.stderr
    out = REPO / "tmp" / "boottest"
    assert (out / "boottest.bin").stat().st_size > 1000
    assert (out / "boottest-kernel.uimg").exists()
