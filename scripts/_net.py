"""Dev host network address detection for the UNVR's TFTP flows.

Shared by scripts/ram-boot-deploy.py, dev.py (uboot-test), and any other
tftpboot-driving path. ONE copy of the detection logic, not hardcoded IPs
that can drift stale in every caller separately.
"""

from __future__ import annotations

import socket
import subprocess
from pathlib import Path

# The lab LAN. The ONE place a 192.168.25.x literal may appear in Python
# (tests/test_lan_identity_single_source.py enforces it).
LAN_SUBNET = "192.168.25.0/24"
# Static 1G (enp0s1) address: woomera-enp0s1's reservation (awto-dan docs/network/ip-registry.toml).
# Used by the TrueNAS maint initramfs (no DHCP there) and every U-Boot flow.
MAINT_1G_IPADDR = "192.168.25.40"
# The address every U-Boot flow gives the box (`setenv ipaddr`): the 1G port's registry
# address (U-Boot 10G TX is broken, #253). Not a lease; the old .140 was inside the DHCP pool.
UNVR_IPADDR = MAINT_1G_IPADDR
# woomera's address per port, from awto-dan docs/network/ip-registry.toml (block .40-.47).
# Static on the box (NetworkManager) + DHCP reservation. Keyed by Linux iface name.
WOOMERA_NIC_IPS = {
    "enp0s1": MAINT_1G_IPADDR,  # 1G
    "enp0s2": "192.168.25.41",  # 10G, the data port
    "enP1p1s0u1u1": "192.168.25.42",  # USB NIC 1
    "enP1p1s0u1u3": "192.168.25.43",  # USB NIC 3
}
WOOMERA_DATA_IP = WOOMERA_NIC_IPS["enp0s2"]
# House NAS `truenas` (registry): API host and its 10G port.
TRUENAS_IP = "192.168.25.64"
TRUENAS_10G_IP = "192.168.25.71"
LAN_GATEWAY = "192.168.25.254"  # ER605; also DNS (registry rules)


def detect_server_ip(peer: str = UNVR_IPADDR, port: int = 69) -> str:
    """This host's local IP on the route to `peer`, via a UDP connect()
    (SOCK_DGRAM connect() only picks a route/local address, sends no packet).

    Was hardcoded (192.168.25.145 in one place, .147 in another) - this
    host's DHCP lease drifts, so a hardcoded serverip silently goes stale:
    every tftpboot request goes to an address nothing is listening on, zero
    RRQs ever arrive, and it looks exactly like a TX hang (all-T retries)
    but isn't. Always detect fresh, right before use - never cache across a
    box power-cycle (U-Boot's own env resets too, so both sides need a
    fresh value each time)."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect((peer, port))
        routed = s.getsockname()[0]
    # a NIC with no carrier keeps its subnet route and wins the lookup (#399): prefer a live one
    live = _live_addrs_on_subnet(peer)
    return routed if not live or routed in live else live[0]


def _live_addrs_on_subnet(peer: str) -> list[str]:
    """IPv4 addresses on interfaces with carrier, in the /24 of `peer`."""
    out = subprocess.run(
        ["ip", "-4", "-o", "addr", "show", "up"], capture_output=True, text=True
    ).stdout
    net = peer.rsplit(".", 1)[0] + "."
    addrs = []
    for line in out.splitlines():
        p = line.split()
        iface, addr = p[1], p[3].split("/")[0]
        try:
            carrier = Path(f"/sys/class/net/{iface}/carrier").read_text().strip()
        except OSError:
            continue
        if carrier == "1" and addr.startswith(net):
            addrs.append(addr)
    return addrs


if __name__ == "__main__":
    print(detect_server_ip())
