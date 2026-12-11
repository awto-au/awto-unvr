# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""al_nand error-propagation invariants (#208, #273, #274, #268).

Source-shape checks; behaviour is covered by tests/test_al_nand.py (host
model) and the box scripts. Shape: the driver is exec_op only, every step
returns its error, and no error-latch or legacy callback is left.
"""

from __future__ import annotations

import re
from pathlib import Path

SRC = (
    Path(__file__).resolve().parent.parent / "modules" / "al_nand" / "al_nand_main.c"
).read_text()


def body(name: str) -> str:
    """Text of the C function `name` (from its signature to the closing brace)."""
    m = re.search(rf"^(?:static )?[\w *]+\b{name}\(", SRC, re.M)
    assert m, f"function {name} not found"
    i = SRC.index("{", m.end())
    depth = 0
    for j in range(i, len(SRC)):
        depth += (SRC[j] == "{") - (SRC[j] == "}")
        if depth == 0:
            return SRC[m.start() : j + 1]
    raise AssertionError(f"unbalanced braces in {name}")


def test_no_latch_and_no_legacy_callbacks_left():
    for gone in (
        "op_err",
        "al_nand_err_set",
        "al_nand_err_report",
        "write_err",
        "chip->legacy",
        "core_waitfunc",
        "cache_pos",
    ):
        assert gone not in SRC, gone


def test_exec_op_is_installed():
    assert re.search(r"\.exec_op\s*=\s*al_nand_exec_op", SRC)


def test_page_hooks_are_installed():
    for hook, fn in {
        "read_page": "al_nand_ecc_read_page",
        "write_page": "al_nand_ecc_write_page",
        "read_page_raw": "nand_read_page_raw",
        "write_page_raw": "nand_write_page_raw",
        "read_oob": "nand_read_oob_std",
        "write_oob": "nand_write_oob_std",
    }.items():
        assert re.search(rf"chip->ecc\.{hook}\s*=\s*{fn};", SRC), hook


def test_exec_op_checks_every_instruction_before_touching_hardware():
    eo = body("al_nand_exec_op")
    assert (
        eo.index("al_nand_check_instr")
        < eo.index("if (check_only)")
        < eo.index("al_nand_dev_select(")
    )


def test_exec_op_stops_at_the_first_error():
    eo = body("al_nand_exec_op")
    assert re.search(r"ret = al_nand_exec_instr\([^;]*;\s*if \(ret\)\s*return ret;", eo)


def test_failed_read_is_poisoned_not_left_stale():
    assert "memset(buf, AL_NAND_READ_POISON" in body("al_nand_read_words")


def test_write_words_has_the_word_alignment_guard():
    assert "WARN_ON(len & 3)" in body("al_nand_write_words")


def test_failed_data_out_undoes_tx_and_wp():
    ww = body("al_nand_write_words")
    fail = ww[ww.index("fail:") :]
    assert "al_nand_wp_set_enable(&nand->nand_obj, 1)" in fail
    assert "al_nand_tx_set_enable(&nand->nand_obj, 0)" in fail


def test_page_program_returns_the_pageprog_result():
    wp = body("al_nand_ecc_write_page")
    assert re.search(r"return nand_prog_page_end_op\(chip\);", wp)


def test_parity_phase_is_a_marker_data_out():
    assert "al_nand_parity_marker" in body("al_nand_ecc_write_page")
    assert "al_nand_parity_marker" in body("al_nand_exec_instr")


def test_corrected_page_reports_bitflips_to_mtd():
    assert "return chip->ecc.strength;" in body("al_nand_ecc_read_page")
