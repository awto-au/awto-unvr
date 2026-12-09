# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""U-Boot SFP media derivation (#237) on the host, against canned EEPROM images.

Builds uboot-port/drivers/net/al_eth/alu_eth_sfp_derive.c with the vendored
awto-sfp-core (sfp_core.c) and a tiny <linux/types.h> shim. Real-module images
in tests/data/sfp/ come from awto-sfp-core's corpus; DAC lengths are synthetic.
Build dir: tmp/test-alu-eth-sfp/. Needs host cc.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "uboot-port" / "drivers" / "net" / "al_eth"
DATA = REPO / "tests" / "data" / "sfp"
BUILD = REPO / "tmp" / "test-alu-eth-sfp"

pytestmark = pytest.mark.skipif(
    shutil.which("cc") is None, reason="needs a host C compiler"
)


def hex_image(name: str) -> bytes:
    buf = bytearray(96)
    for line in (DATA / name).read_text().splitlines():
        m = re.match(r"0x([0-9a-fA-F]+):?\s+(.*)", line)
        if not m:
            continue
        off = int(m.group(1), 16)
        for tok in m.group(2).split():
            if off < 96:
                buf[off] = int(tok, 16)
            off += 1
    return bytes(buf)


@pytest.fixture(scope="module")
def derive():
    shutil.rmtree(BUILD, ignore_errors=True)
    (BUILD / "linux").mkdir(parents=True)
    (BUILD / "linux" / "types.h").write_text(
        "#include <stdint.h>\n#include <stddef.h>\n#include <stdbool.h>\n"
        "typedef uint8_t u8;\ntypedef uint16_t u16;\n"
    )
    exe = BUILD / "harness"
    r = subprocess.run(
        [
            "cc",
            "-std=gnu11",
            "-O1",
            "-w",
            f"-I{BUILD}",
            f"-I{SRC}",
            str(REPO / "tests/c/alu_eth_sfp_host.c"),
            str(SRC / "alu_eth_sfp_derive.c"),
            str(SRC / "sfp_core.c"),
            "-o",
            str(exe),
        ],
        capture_output=True,
        text=True,
    )
    assert r.returncode == 0, r.stderr
    n = [0]

    def run(img: bytes) -> str:
        n[0] += 1
        p = BUILD / f"img{n[0]}.bin"
        p.write_bytes(img)
        # 10 s: pure table lookups, microseconds; a hang is a bug
        r = subprocess.run(
            [str(exe), str(p)], capture_output=True, text=True, timeout=10
        )
        assert r.returncode == 0, r.stderr
        return r.stdout.strip()

    return run


def synth(conn=0x21, b3=0, b6=0, b8=0, b18=0) -> bytes:
    b = bytearray(96)
    b[0], b[2], b[3], b[6], b[8], b[18] = 3, conn, b3, b6, b8, b18
    b[63] = sum(b[:63]) & 0xFF
    return bytes(b)


def test_fitted_sr_optic(derive):
    out = derive(hex_image("FS_SFP-10GSR-85_F2130412915.hex"))
    assert out == "media=10GBASE-SR dac=0 len=3 f1000=0"


def test_real_dac_5m(derive):
    out = derive(hex_image("CISCO-JPC_P3410UD05000-1_JPC223107Q1.hex"))
    assert out == "media=SFP+ DAC (passive) dac=1 len=5 f1000=0"


@pytest.mark.parametrize("m", [1, 3, 7])
def test_passive_dac_lengths(derive, m):
    out = derive(synth(b8=0x04, b18=m))
    assert out == f"media=SFP+ DAC (passive) dac=1 len={m} f1000=0"


def test_dac_length_clamped_and_default(derive):
    assert derive(synth(b8=0x04, b18=100)).endswith("len=15 f1000=0")
    assert derive(synth(b8=0x04, b18=0)).endswith("len=3 f1000=0")


def test_active_dac(derive):
    assert derive(synth(b8=0x08, b18=5)).startswith(
        "media=SFP+ DAC (active) dac=1 len=5"
    )


def test_1000base_sx_forces_1000x(derive):
    out = derive(hex_image("CISCO-FINISAR_GLC-SX-MM_H33A650.hex"))
    assert out == "media=1000BASE-SX dac=0 len=3 f1000=1"


def test_1000base_t_forces_1000x(derive):
    out = derive(hex_image("CISCO-FINISAR_GLC-T_MTC106627.hex"))
    assert out == "media=1000BASE-T dac=0 len=3 f1000=1"


def test_optic_ignores_byte18(derive):
    out = derive(synth(conn=0x07, b3=0x20, b18=9))
    assert out == "media=10GBASE-LR dac=0 len=3 f1000=0"


def test_empty_and_floating_bus(derive):
    assert derive(bytes(96)) == "media=unrecognised dac=0 len=3 f1000=0"
    assert derive(b"\xff" * 96) == "media=unrecognised dac=0 len=3 f1000=0"


def test_short_read_falls_back(derive):
    assert derive(b"\x03" * 10) == "media=unrecognised dac=0 len=3 f1000=0"
