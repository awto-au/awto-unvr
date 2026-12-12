# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""al_ssm descriptor budget and fallback shape, hardware-free (#417, #332).

- Arithmetic from the HAL/driver headers; a Python model of the pre-map
  buffer count that mirrors al_ssm_count_bufs().
- Source-shape checks: the budget runs before any mapping, over-budget goes to
  the fallback, a short scatterlist fails instead of falling back.
"""

from __future__ import annotations

import re
from math import ceil
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
MOD = REPO / "modules" / "al_ssm"
SRC = (MOD / "al_ssm_main.c").read_text()
DRV = (MOD / "al_ssm_drv.h").read_text()
HAL = (MOD / "al_hal_ssm.h").read_text()
PAGE = 4096


def _code(t: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", t, flags=re.S)


def _body(name: str) -> str:
    m = re.search(rf"^(?:static )?\w[\w \*]*\b{name}\([^;{{]*\)\n\{{", SRC, re.M)
    assert m, name
    i, depth = m.end(), 1
    while depth:
        depth += (SRC[i] == "{") - (SRC[i] == "}")
        i += 1
    return _code(SRC[m.end() : i])


def _const(text: str, name: str) -> int:
    expr = re.search(rf"#define {name}\s+(.+)", text).group(1)
    expr = re.sub(r"/\*.*?\*/", "", expr).strip().replace("(", "").replace(")", "")
    expr = re.sub(r"(\d+)\s*\*\s*(\d+)", lambda m: str(int(m[1]) * int(m[2])), expr)
    names = {n: _const(DRV + HAL, n) for n in re.findall(r"AL_SSM_\w+", expr)}
    return eval(expr, {}, names)  # noqa: S307


HAL_SRC = _const(HAL, "AL_SSM_MAX_SRC_DESCS")
HAL_DST = _const(HAL, "AL_SSM_MAX_DST_DESCS")
HW_BUFS = _const(DRV, "AL_SSM_MAX_DATA_BUFS")
PROVEN_BUFS = _const(DRV, "AL_SSM_PROVEN_BUFS")
PROVEN_BYTES = _const(DRV, "AL_SSM_PROVEN_BYTES")
DESC_LEN = _const(DRV, "AL_SSM_MAX_DESC_LEN")


def count_bufs(entries: list[int], nbytes: int) -> int | None:
    """Model of al_ssm_count_bufs(): None = short list (-EINVAL)."""
    n = 0
    for length in entries:
        if not nbytes:
            break
        take = min(length, nbytes)
        n += ceil(take / DESC_LEN)
        nbytes -= take
    return None if nbytes else n


def test_hw_budget_derives_from_hal_constants():
    assert (HAL_SRC, HAL_DST) == (31, 31)
    # tx: data + meta + SA + IV + sign; rx: data + sa/iv/next-iv/sign
    assert HW_BUFS == HAL_SRC - 4 == 27
    assert HW_BUFS + 4 <= min(HAL_SRC, HAL_DST)


def test_defaults_sit_inside_the_hw_budget():
    assert PROVEN_BUFS <= HW_BUFS
    assert PROVEN_BYTES <= _const(DRV, "AL_SSM_MAX_DATA_SIZE")
    # descriptors the HAL writes for the proven shape: data + SA + IV
    assert PROVEN_BUFS + 2 <= HAL_SRC
    assert DESC_LEN < 0x10000  # 16-bit descriptor length field


def test_64k_paged_request_exceeds_the_default_budget():
    paged16 = count_bufs([PAGE] * 16, 16 * PAGE)
    assert paged16 == 16 > PROVEN_BUFS  # the shape that stalled
    assert count_bufs([PAGE] * 15, 15 * PAGE) == PROVEN_BUFS  # proven shape fits
    assert 16 * PAGE > PROVEN_BYTES


def test_max_buffers_per_direction_arithmetic():
    # 27 buffers of 32 KiB would cover 864 KiB; the byte cap is the binding limit
    assert HW_BUFS * DESC_LEN >= _const(DRV, "AL_SSM_MAX_DATA_SIZE")
    assert count_bufs([PAGE] * HW_BUFS, HW_BUFS * PAGE) == HW_BUFS
    assert count_bufs([PAGE] * (HW_BUFS + 1), (HW_BUFS + 1) * PAGE) == HW_BUFS + 1


def test_count_model_matches_split_and_short_lists():
    assert count_bufs([64 * 1024], 64 * 1024) == 2  # one entry splits in two
    assert count_bufs([PAGE] * 15 + [PAGE - 16], 65520) == 16  # 65520 paged
    assert count_bufs([PAGE] * 15, 65520) is None  # old test bug: list too short
    assert count_bufs([PAGE] * 4, 100) == 1  # entries past nbytes are ignored


def test_budget_runs_before_any_mapping():
    p = _body("al_ssm_prepare")
    assert p.index("al_ssm_count_bufs(req->src") < p.index("dma_map_sg")
    assert p.index("al_ssm_count_bufs(req->dst") < p.index("dma_map_sg")
    assert "-E2BIG" in p[: p.index("dma_map_sg")]
    assert "al_ssm_buf_cap()" in p


def test_count_helper_never_maps_or_mutates():
    body = _body("al_ssm_count_bufs")
    assert "dma_" not in body and "sg_mark" not in body and "sg_chain" not in body
    assert "AL_SSM_MAX_DESC_LEN" in body and "sg_next" in body


def test_over_budget_falls_back_but_short_list_fails():
    enq = _body("al_ssm_enqueue")
    pre = enq[enq.index("al_ssm_prepare") :]
    assert pre.index("-EINVAL") < pre.index("al_ssm_do_fallback")


def test_caps_are_clamped_to_the_hw_budget():
    assert "min_t(unsigned int, max_req_bufs, AL_SSM_MAX_DATA_BUFS)" in _body(
        "al_ssm_buf_cap"
    )
    assert "max_req_bytes" in _body("al_ssm_check_len")
    assert "AL_SSM_MAX_DATA_SIZE" in _body("al_ssm_check_len")


def test_bigtest_paged_layout_covers_the_whole_length():
    t = (REPO / "modules" / "al_ssm_bigtest" / "al_ssm_bigtest.c").read_text()
    assert "DIV_ROUND_UP(len, PAGE_SIZE)" in t
    assert "sg_mark_end" in t
    assert "len - i * PAGE_SIZE" in t  # last entry is the remainder
