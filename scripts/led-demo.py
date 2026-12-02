#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Visible LED walk-through on woomera's front panel (runs on the box over ssh).

  ./dev.py led-demo

- Each hddN fault LED on alone for HOLD_S, then each hddN activity LED (trigger none, on), then
  sfp_1g, then the logo: white off, blue on its disk-activity trigger while a direct read runs,
  then everything restored.
"""

from __future__ import annotations

import subprocess
import sys
import time
from pathlib import Path

LEDS = Path("/sys/class/leds")
HOLD_S = 3  # long enough for a person to find and confirm each LED
# Read-only, from the device backing the mirror (letters shift across boots, so resolve it).
ACTIVITY_READ = "dd if=$(findmnt -n -o SOURCE /srv/mirror) of=/dev/null bs=1M count=600 iflag=direct status=none"


def put(led: str, attr: str, val: str) -> None:
    (LEDS / led / attr).write_text(val)


def show(msg: str) -> None:
    print(msg, flush=True)


def trigger_of(led: str) -> str:
    """The active trigger: the bracketed word in sysfs `trigger`."""
    text = (LEDS / led / "trigger").read_text()
    return text.split("[", 1)[1].split("]", 1)[0] if "[" in text else "none"


def box_main() -> int:
    saved = {"ulogo_white": (LEDS / "ulogo_white" / "brightness").read_text().strip()}
    activity = {f"hdd{n}::disk-activity": "none" for n in range(1, 5)}
    for led in activity:
        if (LEDS / led).exists():
            activity[led] = trigger_of(led)
    try:
        for n in range(1, 5):
            led = f"hdd{n}:amber:fault"
            show(f"{led}: ON (bay {n})")
            put(led, "brightness", "1")
            time.sleep(HOLD_S)
            put(led, "brightness", "0")
        for n, led in enumerate(activity, 1):
            if not (LEDS / led).exists():
                show(f"{led}: MISSING (bay {n}) - bay-leds node not bound?")
                continue
            show(f"{led}: ON (bay {n}, trigger was {activity[led]})")
            put(led, "trigger", "none")
            put(led, "brightness", "1")
            time.sleep(HOLD_S)
            put(led, "brightness", "0")
            put(led, "trigger", activity[led])
        show("sfp_1g: ON")
        put("sfp_1g", "brightness", "1")
        time.sleep(HOLD_S)
        put("sfp_1g", "brightness", "0")
        show(
            "ulogo_white: OFF; ulogo_blue (disk-activity) should flicker during a 600 MiB read"
        )
        put("ulogo_white", "brightness", "0")
        subprocess.run(ACTIVITY_READ, shell=True, check=False)
        show("read done: blue should be off again")
        time.sleep(HOLD_S)
    finally:
        put("ulogo_white", "brightness", saved.get("ulogo_white", "1"))
        for led, trig in activity.items():
            if (LEDS / led).exists():
                put(led, "trigger", trig)
        show("restored")
    return 0


def main() -> int:
    if "--local" in sys.argv:
        return box_main()
    here = Path(__file__).resolve().parent
    sys.path.insert(0, str(here))
    from _net import WOOMERA_DATA_IP
    from _repo import make_log

    log = make_log("led-demo")
    host = f"root@{WOOMERA_DATA_IP}"
    subprocess.run(
        ["scp", "-q", str(Path(__file__).resolve()), f"{host}:/root/led-demo.py"],
        check=True,
    )
    r = subprocess.run(
        ["ssh", host, "python3 /root/led-demo.py --local"],
        capture_output=True,
        text=True,
        timeout=45,  # 10 x HOLD_S + ~3 s read + ~2 s ssh = 35 s, x1.25; expiry = box or ssh hung
    )
    log(f"led-demo rc={r.returncode}\n{(r.stdout + r.stderr).rstrip()}")
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
