#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""dtschema validation of the board DTB against the kernel tree's bindings.

- Needs `uv venv tmp/dtschema-venv && uv pip install --python tmp/dtschema-venv/bin/python dtschema`.
- Run `./dev.py build-dtb --tree fedora` first; checks tmp/dtb/unvr-fedora.dtb.
- Findings -> tmp/logs/dtbs-check.log; per-node counts printed. Exit 0 always (informational):
  most findings are binding gaps (#15), not DTS errors.

  ./dev.py dtbs-check
"""

from __future__ import annotations

import collections
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _repo import REPO, kernel_src, make_log  # noqa: E402

log = make_log("dtbs-check")
VENV = REPO / "tmp/dtschema-venv/bin"
DTB = REPO / "tmp/dtb/unvr-fedora.dtb"
OUT = REPO / "tmp/logs/dtbs-check.log"
# schema build over ~5k yaml files; 5x the measured ~20 s
MK_SCHEMA_S = 100
VALIDATE_S = 100


def main() -> int:
    if not (VENV / "dt-validate").exists():
        log("dtschema venv missing: see docstring")
        return 1
    if not DTB.exists():
        log(f"{DTB} missing: run ./dev.py build-dtb --tree fedora")
        return 1
    env = {**os.environ, "PYTHON_GIL": "0"}
    schema = REPO / "tmp/dtschema.json"
    bindings = kernel_src() / "Documentation/devicetree/bindings"
    subprocess.run(
        [str(VENV / "dt-mk-schema"), "-j", "-o", str(schema), str(bindings)],
        env=env,
        check=True,
        timeout=MK_SCHEMA_S,
    )
    r = subprocess.run(
        [str(VENV / "dt-validate"), "-s", str(schema), str(DTB)],
        env=env,
        capture_output=True,
        text=True,
        timeout=VALIDATE_S,
    )
    OUT.write_text(r.stdout + r.stderr)
    nodes = collections.Counter(
        m.group(1)
        for ln in OUT.read_text().splitlines()
        if (m := re.match(r"^\S+\.dtb: (\S+ \([^)]*\)):", ln))
    )
    log(f"{sum(nodes.values())} findings on {len(nodes)} nodes -> {OUT}")
    for node, n in nodes.most_common():
        log(f"  {n:3d}  {node}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
