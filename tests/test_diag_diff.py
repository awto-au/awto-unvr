"""diag-diff: D2 block parsing and diffing (#419)."""

import importlib.util
import os
from pathlib import Path

os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")
_spec = importlib.util.spec_from_file_location(
    "dd", Path(__file__).resolve().parent.parent / "scripts" / "diag-diff.py"
)
dd = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(dd)

LOG = """\
handle_link: PCIE_0: Link up
U-Boot 2026.07
D2 gpio0_c+0x0 0x00000400 0x00000001
D2 pbs_mux+0x0 0xfd8a8138 0x00001111
D2BLK done
handle_link: PCIE_0 no link found
U-Boot 2026.07
D2 gpio0_c+0x0 0x00000400 0x00000001
D2 pbs_mux+0x0 0xfd8a8138 0x00002111
D2 only_bad+0x0 0xfd8a8144 0x5
""".splitlines()


def test_blocks_labelled():
    blocks = dd.parse_blocks(LOG)
    assert [b["label"] for b in blocks] == ["good", "bad"]
    assert blocks[0]["regs"][0xFD8A8138] == ("pbs_mux+0x0", 0x1111)


def test_diff_changed_and_missing():
    g, b = dd.pick(dd.parse_blocks(LOG), None, None)
    rows = dd.diff(g, b)
    assert rows == [
        (0xFD8A8138, "pbs_mux+0x0", 0x1111, 0x2111),
        (0xFD8A8144, "only_bad+0x0", None, 0x5),
    ]


def test_no_banner_no_blocks():
    assert dd.parse_blocks(["D2 a+0x0 0x1 0x2"]) == []


def test_fault_value_diffs_against_number():
    log = ["U-Boot 2026", "D2 a+0x0 0x1 0x5", "U-Boot 2026", "D2 a+0x0 0x1 FAULT"]
    g, b = dd.pick(dd.parse_blocks(log), None, None)
    assert dd.diff(g, b) == [(1, "a+0x0", 5, dd.FAULT)]
    assert dd.fmt(dd.FAULT) == "FAULT"
