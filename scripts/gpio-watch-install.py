#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Install/remove the always-on GPIO change logger (gpio-top.py --headless) on woomera.

  ./scripts/gpio-watch-install.py install | remove | status | tail [-n N]

- Service awto-gpio-watch; log /var/log/awto/gpio-top-changes.log (appended across boots).
- Polls 48 SoC lines every REFRESH_S; logs transitions only.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _bootsel import ssh  # noqa: E402

import _box  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("gpio-watch-install")
UNIT = """[Unit]
Description=Awto GPIO change logger
[Service]
Environment=GPIO_TOP_LOG_DIR=/var/log/awto
ExecStart=/usr/bin/python3 /opt/awto/gpio-top.py --headless
Restart=always
RestartSec=5
[Install]
WantedBy=multi-user.target
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("op", choices=("install", "remove", "status", "tail"))
    ap.add_argument("-n", type=int, default=30)
    a = ap.parse_args()
    ip = _box.require()
    if a.op == "install":
        ssh(ip, "mkdir -p /opt/awto /var/log/awto")
        ssh(
            ip, "cat > /opt/awto/gpio-top.py", stdin=(HERE / "gpio-top.py").read_bytes()
        )
        ssh(
            ip, "cat > /etc/systemd/system/awto-gpio-watch.service", stdin=UNIT.encode()
        )
        ssh(ip, "systemctl daemon-reload && systemctl enable --now awto-gpio-watch")
    elif a.op == "remove":
        ssh(
            ip,
            "systemctl disable --now awto-gpio-watch; rm -f /etc/systemd/system/awto-gpio-watch.service",
        )
    elif a.op == "tail":
        log(ssh(ip, f"tail -n {a.n} /var/log/awto/gpio-top-changes.log"))
        return 0
    log(ssh(ip, "systemctl is-active awto-gpio-watch; ls -l /var/log/awto"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
