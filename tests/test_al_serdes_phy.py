# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""SerDes PHY provider wiring (#409): DT binding, module split, no HAL-direct path in al_eth."""

from __future__ import annotations

import os
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
ETH = REPO / "modules" / "al_eth"
PHY = REPO / "modules" / "al_serdes_phy"


def test_provider_node_has_phy_cells() -> None:
    dtsi = (REPO / "dts" / "alpine-v2.dtsi").read_text()
    node = re.search(r"serdes: serdes@\w+ \{(.*?)\n\t\t\};", dtsi, re.S)
    assert node, "serdes node missing"
    assert "#phy-cells = <2>;" in node.group(1)


def test_10g_port_takes_its_lane_by_phandle() -> None:
    dts = (REPO / "dts" / "alpine-v2-ubnt-unvr-ea16.dts").read_text()
    port = re.search(r"ethernet@fc200000 \{(.*?)\n\t\t\};", dts, re.S)
    assert port, "10G port node missing"
    body = port.group(1)
    assert "phys = <&serdes 3 0>;" in body
    assert 'phy-names = "serdes";' in body
    # the phys lane and the board-params lane must agree (al_eth warns otherwise)
    assert "serdes-grp = <3>;" in body and "serdes-lane = <0>;" in body


def test_al_eth_has_no_hal_direct_serdes_path() -> None:
    """al_eth must not link the SerDes HAL or call the group glue directly."""
    for f in ETH.glob("*.c"):
        text = f.read_text()
        assert "alpine_serdes_" not in text.replace(
            "alpine_serdes_eth_mode_set()", ""
        ), f
    mk = (ETH / "Makefile").read_text()
    for gone in ("al_hal_serdes_hssp.o", "alpine_serdes.o", "al_serdes.o"):
        assert gone not in mk, f"al_eth still builds {gone}"
    assert not (ETH / "alpine_serdes.c").exists()


def test_provider_module_builds_the_hal() -> None:
    mk = (PHY / "Makefile").read_text()
    for obj in ("al_serdes_phy_main.o", "al_hal_serdes_hssp.o", "alpine_serdes.o"):
        assert obj in mk
    assert "set_mode" in (PHY / "al_serdes_phy_main.c").read_text()


def test_provider_is_built_before_al_eth() -> None:
    os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")
    sys.path.insert(0, str(REPO / "scripts"))
    import _kbuild

    mods = list(_kbuild.OOT_MODULES)
    assert mods.index("al_serdes_phy") < mods.index("al_eth")
