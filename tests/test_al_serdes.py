# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""SerDes group glue (al_serdes_phy) on the host: real alpine_serdes.c + al_serdes.c + HSSP HAL.

Covers the bug class from awto-tl-st1008f 0449e61 (#395): every group and every
lane shared code can reach, odd lanes included, has full ops, and no lane writes
another lane's register page. Fake: the kernel (tests/c/kshim/kshim_serdes.h)
and the HSSP indirect register file. U-Boot's al_serdes_10g.c uses the same HAL
(hal-drift guards the copy) but needs the U-Boot tree, so only the Linux glue is
built here.

Build dir: tmp/test-al-serdes/ (not system /tmp). Needs a host cc.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
MOD = REPO / "modules" / "al_serdes_phy"
CDIR = REPO / "tests" / "c"
BUILD = REPO / "tmp" / "test-al-serdes"

pytestmark = pytest.mark.skipif(
    shutil.which("cc") is None, reason="needs a host C compiler"
)

CASES = [
    "all_groups_have_ops",
    "no_dt_hands_out_nothing",
    "bad_group_rejected",
    "every_lane_tx_rx_params",
]

SOURCES = [
    "al_serdes.c",
    "alpine_serdes.c",
    "al_hal_serdes_hssp.c",
    "al_hal_serdes_hssp.h",
    "al_hal_serdes_hssp_regs.h",
    "al_hal_serdes_hssp_internal_regs.h",
    "al_hal_serdes_interface.h",
    "al_hal_common.h",
    "al_hal_reg_utils.h",
    "al_hal_types.h",
    "al_serdes.h",
    "alpine_serdes.h",
]


def build_harness(src_dir: Path = MOD, build: Path = BUILD) -> Path:
    """Compile the harness around the al_serdes_phy sources in src_dir."""
    if build.exists():
        shutil.rmtree(build)
    (build / "kshim").mkdir(parents=True)
    for f in SOURCES:
        shutil.copy(src_dir / f, build / f)
    # the two plat headers are the only host-specific part of the HAL
    shutil.copy(CDIR / "host_plat_types.h", build / "al_hal_plat_types.h")
    shutil.copy(CDIR / "host_serdes_plat_services.h", build / "al_hal_plat_services.h")
    shutil.copy(CDIR / "kshim" / "kshim_serdes.h", build / "kshim" / "kshim_serdes.h")
    shutil.copy(CDIR / "al_serdes_host.c", build / "harness.c")
    names = set(
        re.findall(
            r"#include <(linux/[\w./-]+)>", (build / "alpine_serdes.c").read_text()
        )
    )
    for n in names:
        p = build / "kshim" / n
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text('#include "kshim_serdes.h"\n')
    exe = build / "harness"
    r = subprocess.run(
        [
            "cc",
            "-std=gnu11",
            "-O1",
            "-g",
            "-w",
            f"-I{build}",
            f"-I{build / 'kshim'}",
            str(build / "harness.c"),
            str(build / "al_serdes.c"),
            str(build / "al_hal_serdes_hssp.c"),
            "-o",
            str(exe),
        ],
        capture_output=True,
        text=True,
    )
    assert r.returncode == 0, r.stderr
    return exe


@pytest.fixture(scope="module")
def harness() -> Path:
    return build_harness()


@pytest.mark.parametrize("case", CASES)
def test_al_serdes_host(harness: Path, case: str):
    # 30 s: a case is a few thousand fake register accesses (~ms); a hang is a bug
    r = subprocess.run([str(harness), case], capture_output=True, text=True, timeout=30)
    out = r.stdout + r.stderr
    assert not re.search(r"^FAIL", r.stdout, re.M), out
    assert r.returncode == 0, out
    assert r.stdout.count("PASS") >= 1, out
