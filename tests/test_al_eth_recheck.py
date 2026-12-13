# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""al_eth completion re-check after unmask (#418), on the host.

Builds modules/al_eth/al_eth_recheck.h against the real HAL headers
(modules/al_hal) with the al_dma plat shims and a fake napi / crhp register.
Build dir: tmp/test-al-eth-recheck/. Needs a host cc.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
CDIR = REPO / "tests" / "c"
BUILD = REPO / "tmp" / "test-al-eth-recheck"

pytestmark = pytest.mark.skipif(
    shutil.which("cc") is None, reason="needs a host C compiler"
)


@pytest.fixture(scope="module")
def harness() -> Path:
    if BUILD.exists():
        shutil.rmtree(BUILD)
    (BUILD / "kshim").mkdir(parents=True)
    for f in (REPO / "modules" / "al_hal").glob("*.h"):
        shutil.copy(f, BUILD / f.name)
    shutil.copy(REPO / "modules/al_eth/al_eth_recheck.h", BUILD)
    shutil.copy(CDIR / "host_dma_plat_types.h", BUILD / "al_hal_plat_types.h")
    shutil.copy(CDIR / "host_dma_plat_services.h", BUILD / "al_hal_plat_services.h")
    shutil.copy(CDIR / "kshim" / "kshim.h", BUILD / "kshim" / "kshim.h")
    shutil.copy(CDIR / "al_eth_recheck_host.c", BUILD / "harness.c")
    exe = BUILD / "harness"
    r = subprocess.run(
        [
            "cc",
            "-std=gnu11",
            "-O1",
            "-g",
            "-w",
            f"-I{BUILD}",
            f"-I{BUILD / 'kshim'}",
            str(BUILD / "harness.c"),
            "-o",
            str(exe),
        ],
        capture_output=True,
        text=True,
    )
    assert r.returncode == 0, r.stderr
    return exe


@pytest.mark.parametrize("case", ["rx", "tx"])
def test_recheck_schedules_only_when_pending(harness: Path, case: str):
    r = subprocess.run([str(harness), case], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and "PASS" in r.stdout, r.stdout + r.stderr
