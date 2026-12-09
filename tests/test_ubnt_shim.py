# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""ubnt_shim board lookup on the host (#383): shortname must resolve for any boardid."""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "tmp" / "test-ubnt-shim"

pytestmark = pytest.mark.skipif(
    shutil.which("cc") is None, reason="needs a host C compiler"
)

HARNESS = r"""
#include <stdio.h>
#include "ubnt_boards.h"
int main(void)
{
	unsigned int ids[] = { 0xea16, 0xea1a, 0xea20, 0x0000, 0xffff, 0xbeef };
	for (unsigned int i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		const struct ubnt_board *b = ubnt_board_for(ids[i], UBNT_DEFAULT_SYSID);
		printf("%04x %s %s\n", ids[i], b->name, b->shortname);
	}
	printf("pro-default %s\n", ubnt_board_for(0x1234, 0xea20)->shortname);
	return 0;
}
"""


def test_shortname_always_resolves():
    (BUILD / "linux").mkdir(parents=True, exist_ok=True)
    (BUILD / "linux" / "types.h").write_text(
        "#include <stdint.h>\ntypedef uint16_t u16;\n"
    )
    src, exe = BUILD / "t.c", BUILD / "t"
    src.write_text(HARNESS)
    subprocess.run(
        [
            "cc",
            "-Wall",
            "-Werror",
            f"-I{BUILD}",
            f"-I{REPO / 'modules' / 'ubnt_shim'}",
            "-o",
            str(exe),
            str(src),
        ],
        check=True,
        timeout=60,
    )
    out = subprocess.run(
        [str(exe)], capture_output=True, text=True, check=True, timeout=10
    ).stdout.splitlines()
    got = {line.split()[0]: line.split()[-1] for line in out}
    assert got["ea16"] == got["ea1a"] == "UNVR4"
    assert got["ea20"] == "UNVRPRO"
    # Unknown / zero ids fall back to the default board, never an empty name.
    assert got["0000"] == got["ffff"] == got["beef"] == "UNVR4"
    assert got["pro-default"] == "UNVRPRO"
