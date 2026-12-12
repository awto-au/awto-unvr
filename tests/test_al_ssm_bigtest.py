# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""al_ssm_bigtest source shape (#332), hardware-free."""

from __future__ import annotations

import re
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SRC = (REPO / "modules" / "al_ssm_bigtest" / "al_ssm_bigtest.c").read_text()
SSM = (REPO / "modules" / "al_ssm" / "al_ssm_main.c").read_text()


def test_sizes_cover_big_requests():
    m = re.search(r"sizes\[\]\s*=\s*\{([^}]*)\}", SRC)
    assert m
    sizes = [eval(x.strip()) for x in m.group(1).split(",") if x.strip()]
    assert sizes == sorted(sizes)
    for want in (4096, 65536, 65536 + 4096, 131072, 262144):
        assert want in sizes


def test_bounded_wait():
    assert re.search(r"#define BIGTEST_TIMEOUT_MS\s+5000", SRC)
    assert "wait_for_completion_timeout" in SRC
    assert "wait_for_completion(" not in SRC


def test_hw_by_driver_name_and_registered():
    for drv in re.findall(r'\{ "([\w-]+-al-ssm)"', SRC):
        assert f'"{drv}"' in SSM
    assert "cbc-aes-al-ssm" in SRC and "xts-aes-al-ssm" in SRC
    for sw in re.findall(r'"(cbc-aes-neon|xts-aes-ce)"', SRC):
        assert "al-ssm" not in sw


def test_fails_load_and_prints_before_submit():
    assert "-EAGAIN" in SRC
    assert SRC.index('"al_ssm_bigtest: submit') < SRC.index("run_one(hw")
