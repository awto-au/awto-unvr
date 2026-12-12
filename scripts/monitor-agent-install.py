#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Install the LAN-monitor agents on woomera: snmpd (house communities, LAN-only) + syslog forward (#411).

- snmpd: v2c, house read/write communities (secrets `omada.snmp_community` / `omada.snmp_write_community`),
  accepted only from the house LAN; IF-MIB + system via net-snmp defaults. snmpd.conf is root 600.
- Verify = lizard's Prometheus reports this box's snmp target `up` (awto-terminal hosts/lizard/monitoring.md).
- syslog: rsyslog forwards everything to the monitor box over UDP, disk-assisted queue so a dead monitor never blocks.
- Idempotent: files are rewritten only when different; services restarted only on change.
- The monitor box address comes from the IP registry, not from here (awto-terminal/network/ip-registry.toml).

  ./dev.py monitor-agent-install            # install + verify
  ./dev.py monitor-agent-install --check    # verify only
"""

from __future__ import annotations

import argparse
import json
import sys
import time
import tomllib
import urllib.parse
import urllib.request
from pathlib import Path

import yaml

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import _bootsel as bs  # noqa: E402

import _box  # noqa: E402
from _net import LAN_SUBNET  # noqa: E402
from _repo import make_log  # noqa: E402

log = make_log("monitor-agent-install")
REGISTRY = Path("/mnt/2tb/git/awto-terminal/network/ip-registry.toml")
MONITOR_NAME = "lizard-eno1"
# dnf on a 4 GB arm box over WAN: ~20 MB of rpms; 5x the measured ~20 s.
DNF_TIMEOUT_S = 100
SECRETS = Path.home() / ".config/awto/secrets.yaml"
PROM_PORT = 9090
# lizard scrapes every 60 s with a 20 s timeout: a fixed agent shows up within 80 s; 1.25x.
PROM_WAIT_S = 100
PROM_POLL_S = 5
# One LAN HTTP query to Prometheus: ~10 ms; 5 s = a dead monitor, not a slow one.
HTTP_TIMEOUT_S = 5


def community(key: str = "snmp_community") -> str:
    return yaml.safe_load(SECRETS.read_text())["omada"][key]


def monitor_ip() -> str:
    reg = tomllib.loads(REGISTRY.read_text())
    for entry in _walk(reg):
        if entry.get("name") == MONITOR_NAME and "ip" in entry:
            return entry["ip"]
    raise SystemExit(f"{MONITOR_NAME} not found in {REGISTRY}")


def _walk(node):
    if isinstance(node, dict):
        yield node
        for v in node.values():
            yield from _walk(v)
    elif isinstance(node, list):
        for v in node:
            yield from _walk(v)


def snmpd_conf(mon: str) -> str:
    return (
        "# managed by scripts/monitor-agent-install.py (#411)\n"
        "agentAddress udp:161\n"
        f"rocommunity {community()} {LAN_SUBNET}\n"
        f"rwcommunity {community('snmp_write_community')} {LAN_SUBNET}\n"
        "sysLocation woomera (UNVR)\n"
        "sysServices 72\n"
        "includeAllDisks 10%\n"
    )


def rsyslog_conf(mon: str) -> str:
    return (
        "# managed by scripts/monitor-agent-install.py (#411)\n"
        '*.* action(type="omfwd" target="' + mon + '" port="514" protocol="udp"\n'
        '       queue.type="LinkedList" queue.size="2000" queue.saveOnShutdown="off"\n'
        '       action.resumeRetryCount="-1")\n'
    )


def put(ip: str, path: str, text: str) -> bool:
    cur = bs.ssh(ip, f"cat {path} 2>/dev/null || true")
    if cur == text:
        return False
    bs.ssh(ip, f"umask 077; cat > {path}", stdin=text.encode())
    return True


def prom_health(mon: str, ip: str) -> str:
    """lizard's view of this box: health of the snmp target for ip, '' if not a target."""
    q = urllib.parse.urlencode({"state": "active"})
    url = f"http://{mon}:{PROM_PORT}/api/v1/targets?{q}"
    with urllib.request.urlopen(url, timeout=HTTP_TIMEOUT_S) as r:
        targets = json.load(r)["data"]["activeTargets"]
    for t in targets:
        if t["labels"].get("job") == "snmp" and t["labels"].get("instance") == ip:
            return f"{t['health']} {t.get('lastError') or ''}".strip()
    return ""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="verify only")
    args = ap.parse_args()
    mon = monitor_ip()
    ip = _box.require()
    if not args.check:
        bs.ssh(
            ip,
            "rpm -q net-snmp net-snmp-utils >/dev/null 2>&1 || dnf -y -q install net-snmp net-snmp-utils",
            timeout=DNF_TIMEOUT_S,
        )
        if put(ip, "/etc/snmp/snmpd.conf", snmpd_conf(mon)):
            log("snmpd.conf written")
        bs.ssh(ip, "chmod 600 /etc/snmp/snmpd.conf")
        bs.ssh(ip, "systemctl enable snmpd >/dev/null 2>&1; systemctl restart snmpd")
        if put(ip, "/etc/rsyslog.d/90-awto-forward.conf", rsyslog_conf(mon)):
            log("rsyslog forward written")
        bs.ssh(ip, "systemctl restart rsyslog")
    rc = 0
    st = bs.ssh(ip, "systemctl is-active snmpd rsyslog | paste -sd' '").strip()
    log(f"snmpd rsyslog: {st}")
    rc |= st != "active active"
    listen = bs.ssh(ip, "ss -lun | grep -c ':161 '").strip()
    log(f"udp/161 listeners: {listen}")
    rc |= listen == "0"
    t0 = time.monotonic()
    health = prom_health(mon, ip)
    while not health.startswith("up") and time.monotonic() - t0 < PROM_WAIT_S:
        time.sleep(PROM_POLL_S)
        health = prom_health(mon, ip)
    log(
        f"lizard snmp target {ip}: {health or 'not a target'} ({time.monotonic() - t0:.0f} s)"
    )
    rc |= not health.startswith("up")
    bs.ssh(ip, "logger -t awto-monitor 'syslog forward test (#411)'")
    log(f"sent test syslog to {mon}:514; check /var/log/remote/<ip>/ on the monitor")
    return int(rc)


if __name__ == "__main__":
    sys.exit(main())
