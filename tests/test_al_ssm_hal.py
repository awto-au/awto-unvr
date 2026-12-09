# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""al_ssm HAL changes for the submit path (#412), on the host.

Compiles the REAL modules/al_ssm/al_hal_ssm_crypto.c with host plat headers:
- a per-key SA template + al_crypto_hw_sa_set_enc_iv() is byte-identical to a full SA init
- the batched doorbell rings rx (summed count) before tx

Build dir: tmp/ (not system /tmp). Needs a host cc.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
HAL = REPO / "modules" / "al_ssm"
CDIR = REPO / "tests" / "c"
BUILD = REPO / "tmp" / "test-al-ssm-hal"

pytestmark = pytest.mark.skipif(
    shutil.which("cc") is None, reason="needs a host C compiler"
)


def _build() -> Path:
    if BUILD.exists():
        shutil.rmtree(BUILD)
    BUILD.mkdir(parents=True)
    for f in HAL.glob("*.[ch]"):
        shutil.copy(f, BUILD / f.name)  # follows the al_hal symlinks
    shutil.copy(CDIR / "host_plat_types.h", BUILD / "al_hal_plat_types.h")
    shutil.copy(CDIR / "host_plat_services.h", BUILD / "al_hal_plat_services.h")
    shutil.copy(CDIR / "al_ssm_hal_host.c", BUILD / "harness.c")
    exe = BUILD / "harness"
    r = subprocess.run(
        [
            "cc",
            "-std=gnu11",
            "-w",
            "-D__must_check=",
            "-D__iomem=",
            "-DINLINE=inline",
            "-Dpr_debug(...)=((void)0)",
            "-Dpr_err(...)=((void)0)",
            "-Dal_debug(...)=((void)0)",
            "-include",
            "inttypes.h",
            f"-I{BUILD}",
            str(BUILD / "harness.c"),
            str(BUILD / "al_hal_ssm_crypto.c"),
            "-o",
            str(exe),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert r.returncode == 0, r.stderr[-1500:]
    return exe


def test_sa_template_and_iv_equal_full_init_and_doorbell_order():
    exe = _build()
    r = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    assert "sa template + iv == full init" in r.stdout
    assert "doorbell: rx 5 then tx 12" in r.stdout
