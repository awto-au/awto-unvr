# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""scripts/usb-perf.py: --write must hand every disk serial to the guard (a 2026-12-02 bug passed an empty list)."""

from __future__ import annotations

import importlib.util
import os
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "scripts"))
os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")
_spec = importlib.util.spec_from_file_location(
    "usb_perf", REPO / "scripts" / "usb-perf.py"
)
up = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(up)


def test_single_serial_is_kept():
    assert up.write_serials(["173818E360CB"]) == ["173818E360CB"]


def test_sweep_word_and_knobs_pair_are_dropped():
    argv = ["sweep", "--knobs", "baseline,sched_none", "A1", "B2"]
    assert up.write_serials(argv) == ["A1", "B2"]


def test_knobs_after_serials():
    assert up.write_serials(["A1", "--knobs", "baseline"]) == ["A1"]


def test_guard_refuses_empty_serial_list():
    with pytest.raises(SystemExit):
        up.guard_write([])
