#!/usr/bin/env python3
"""The one test/benchmark harness for woomera. Add subtests here; do not add
another script (see "Not in here", #312). One run writes a comparable JSON snapshot;
--compare diffs two; --idle runs the suite unattended and prints only trouble.

Subtests (each is a function taking a Report; metrics land in the snapshot and
--compare / --idle pick them up by name):
- health: al_eth vermagic vs running kernel, carrier + speed, MAC error
  counters, adaptive RX moderation off (#304), driver-side drops and RX refill shortfalls (#296, #305), kernel-log trouble lines. (test-eth.py's non-throughput half.)
- eth: bidirectional iperf3, 4 streams, per port (1G, 10G, any USB NIC), bound
  with `--bind-dev` on BOTH ends (box server too: it carries the box->host leg,
  #315); a plain -B bind picks the wrong NIC (#121). A reading above the link
  speed FAILs as INVALID.
  Also per al_eth port: UDP/IPv6 with and without a hop-by-hop header, received
  here; a lost header-carrying datagram is a TX checksum-offload fault (#297).
- crypto: AES-256-XTS via AF_ALG. It binds by generic name, so it measures
  whichever driver wins on priority; /proc/crypto names it. al_ssm cannot win:
  AF_ALG masks it by design (#267), so these are CE numbers.
- disk / usb: `hdparm -t --direct` on each disk (read-only, root disk included).
  USB also records the negotiated link speed. hdparm understates ~4x against
  `fio --direct=1`: use the numbers for A/B only.
- dma: dmatest on dma0chan0, copy + xor, 20000 iterations; >0 failures FAILs,
  iops are metrics. Then an oversize run (131072 B; only 'prep error' may fail,
  #290). Every run starts and ends with `echo 0 > run`, so back-to-back runs
  exercise channel free/alloc (#289). dmatest is never unloaded: a dmatest
  thread outlives the module and holds the channel until reboot. A held channel
  (`in_use` > 0 with run=N) or an un-stoppable run is a SKIP, never a hang.
  The old "reload wedges the engine, so no dma" exclusion (#23) was our missing
  queue reset (#289).
- usb-fio (opt-in, #360): per USB disk (TRAN=usb): bridge VID:PID, negotiated
  speed, bound driver (uas / usb-storage, sysfs + `lsusb -t`), TRIM (`lsblk -D`);
  fio --direct=1 --readonly on the raw device: seq 1M read QD1/QD32, 4k randread
  QD1/QD32, 10 s each; same jobs on the SATA SSD. No USB disk = SKIP line.
  --usb-fio-write adds write jobs (first 1G), only onto a disk passing
  usb-ssd.py's guard + scripts/usb-ssd-devices.json; anything else is REFUSED.
  Metric names use VID:PID, not sdX or driver, so UAS vs BOT snapshots --compare.
  Forced BOT = kernel cmdline `usb-storage.quirks=<vid>:<pid>:u` + reboot; the
  run only reports it (check `bot-rerun`). Flow: run, add quirk, reboot, run,
  --compare. No cross-reboot automation here.
- pool-fio / pool-nfs (opt-in, never --idle): `--pool-fio POOL` creates POOL/bench
  (seq: recordsize 1M, rnd: 16K), 8G files (> 2x RAM), O_DIRECT, incompressible
  data; seq 1M QD1/16 read+write, 4k rand QD1/32; whole-box CPU busy % from
  /proc/stat per job; destroys POOL/bench after. `--pool-nfs POOL` mounts a
  temporary share of POOL/bench/nfs (box enp0s2 address, MAC checked in
  ip neigh) on this host: seq 1M QD16 r/w + 4k randread QD1/32; share deleted
  by id. Refuses if POOL/bench exists. Metrics follow usb-fio's (MB/s, iops).
- pool-crypt (opt-in, never --idle, #368): `--pool-crypt POOL` writes a 4 GiB urandom file
  (pre-cached in page cache from /var/tmp) with `dd bs=1M conv=fsync` into fresh datasets
  POOL/benchcrypt/{off,gcm,ccm} (compression=off recordsize=1M; gcm/ccm =
  encryption=aes-256-gcm/ccm, passphrase on stdin); MB/s + whole-box CPU busy %; datasets
  destroyed after. Records the active icp_aes_impl / icp_gcm_impl in the snapshot info:
  switch them in /sys/module/zfs/parameters/ between runs to compare impls.
- btrfs-mirror (opt-in, never --idle, #372): `--btrfs-mirror` fio (8G, direct=1) on the btrfs
  RAID1 at /srv/mirror: seq 1M w/r, 4k rand r/w, whole-box CPU %; SKIP if nothing mounted.
  `--btrfs-config CSUM[:mountopts] --btrfs-serials A B --i-accept-wipe` wipes exactly those
  two WD82PURZ serials (refuses protected/mounted/other), mkfs raid1, mounts, benches;
  repeatable. `--btrfs-raw SERIAL` = single-disk ceiling. `--hash` = AF_ALG hash MB/s per
  driver; `--crypt-impls` = dm-crypt aes-xts per driver on zram. docs/btrfs-mirror.md.
- opt-in, never in --idle: --dma-reload (rmmod/modprobe al_dma; wedge risk until
  #289 is verified on hardware, reboot after), --dma-pq (#169), --ssm (al_ssm
  through dm-crypt: ops landed, cmp integrity, quiesce; drives #300/#182),
  --stress (memtester + stress-ng; heavy, needs both installed).

Baselines (bench-history/baseline.json; --idle compares against it):
- Measured 2026-10-11, kernel 7.3.0-rc6-6bd513f+, one run each:
  - dma0chan0, 20000 iterations: copy 0 failures 13716 iops; xor 0 failures
    12743 iops.
  - eth 10G, `--bind-dev enp0s2`, 4 streams: 8.59-9.38 Gbit/s, 0 retransmits.
    Stored: 8590 (low end). Taken one direction at a time; this suite runs
    --bidir, so the first attended run may sit lower: re-baseline.
  - eth 1G: 941 Mbit/s each way from a same-switch host (#351); the 100 Mb/s
    seen earlier was the switch uplink.
  - link speeds: enp0s2 10000 Mb/s; enp0s1 stored value is stale, re-baseline
    at the 1G retest.
- No stored baseline: crypto, sata, usb. Their checks still FAIL on error.
- Tolerances: 10% below baseline (eth, --compare's threshold), 20% for dma
  iops (one baseline run; CPU scheduling moves dmatest), 0% for link speed.
- Re-baseline: an all-green attended run with --save-baseline.

Idle mode (--idle):
- Loop: probe, run the suite, wait --idle-gap (300 s), repeat. Stop: Ctrl-C or
  SIGTERM; the cycle's dmatest run and iperf3 servers are stopped first.
- "Otherwise idle" = none of: 1-min load > 0.75; a dmatest run or thread on the
  box; box processes (iperf3, fio, dd, hdparm, rsync, scp, dnf, modprobe,
  badblocks, nandwrite, ...); a login on the box active in the last 300 s
  (tty atime; --idle-allow-sessions ignores this); a deploy, flash, build or
  other benchmark on this host; an iperf3 client on this host's :5701 server.
  Re-checked before every subtest (load excluded: it is ours); a box that stops
  being idle discards the cycle. Busy: log the reason, re-probe in 60 s.
- Terminal gets only: FAIL <check>, REGRESSION <metric> (needs 2 consecutive
  cycles), RECOVERED, STARVED (30 busy cycles in a row), WEDGED (an ssh call
  hit its limit or the engine would not stop: exit 2, reboot the box).
  A finding is printed when it appears, not again while it persists.
- Everything (skips, per-cycle summary, metrics when something is off) goes to
  tmp/logs/bench-all.log; the last full snapshot to tmp/bench-idle-last.json.
- One instance at a time (tmp/bench-all-idle.lock).
- Health looks only at kernel-log lines and counter growth since idle started.

Not in here (standalone on purpose):
- soak-test.py: hour-long concurrent eth+SATA+USB load; a different question
  (`./dev.py soak-test`).
- nand-write-test.py: flash writes, needs per-run approval.
- i2c-wedge-test.py: provokes the bus wedge on purpose. usb-disk-bench.py:
  destructive `badblocks -w` integrity pass, runs on the box.
- reboot-verify-woomera.py: reboots the box. uboot-*.py/*.tcl, cpuon-xhci-test.py,
  catch-uboot.py: serial console / U-Boot stage.
- verify-nand-reads.py, sfp-ddm.py, eth-watch.py, tx-gap-probe.py: single-issue
  diagnostics (NAND reads vs a backup, i2c DDM, #111/#121 probes).
- Retired to debris/scripts/: al-dma-verify.py, test-eth.py, al-ssm-stress.py,
  mem-stress-woomera.py, hwverify-woomera.py (their checks live above).

  ./scripts/bench-all.py                            # full run, snapshot to bench-history/
  ./scripts/bench-all.py --out tmp/before.json      # throwaway snapshot instead
  ./scripts/bench-all.py --compare tmp/before.json tmp/after.json
  ./scripts/bench-all.py --skip-eth --skip-crypto --skip-disk --skip-usb   # health + dma
  ./scripts/bench-all.py --dma-reload --i-accept-a-reboot
  ./scripts/bench-all.py --usb-fio --skip-health --skip-eth --skip-crypto --skip-disk --skip-usb --skip-dma
  ./scripts/bench-all.py --ssm                      # al_ssm through dm-crypt
  ./scripts/bench-all.py --save-baseline            # all-green run -> baseline.json
  ./scripts/bench-all.py --idle                     # unattended, errors only

Snapshots default to bench-history/ (git-tracked, NOT tmp/) so there is a
committed record to diff against: `git log --oneline bench-history/` is the run
history. Commit each snapshot right after it is taken.
"""

from __future__ import annotations

import argparse
import base64
import datetime
import fcntl
import json
import os
import re
import secrets
import shlex
import signal
import socket
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path

import _box

DEFAULT_ROOT_PASSWORD = "unvr"  # documented default, see docs/fedora-on-ssd.md
LOG = Path("tmp/logs/bench-all.log")
LOCK = Path("tmp/bench-all-idle.lock")  # one --idle run at a time

# Box port -> dev-host NIC. dev_iface is preferred; if absent (host NICs get
# renamed/reshuffled), the first host NIC at dev_speed with an IPv4 is used.
# 1G also runs from the host's 10G NIC: enp5s0 reaches sw1 via a 100M uplink (#351).
ETH_PAIRS = (
    {
        "box_iface": "enp0s1",
        "dev_iface": "enp8s0",
        "dev_speed": 10000,
        "label": "1G",
        "box_mac": _box.MAC_1G,
        "port": 5602,
    },
    {
        "box_iface": "enp0s2",
        "dev_iface": "enp8s0",
        "dev_speed": 10000,
        "label": "10G",
        "box_mac": _box.MAC_10G,
        "port": 5603,
    },
)

# Dev-host NICs available to pair against USB-attached box interfaces, which
# are discovered at run time (below) rather than hardcoded: their names encode
# the USB topology (enP1p1s0u1u1, ...) and change if the dock is replugged
# into a different port or hub chain.
USB_ETH_DEV_IFACES = ("enp6s0f0", "enp6s0f1")
USB_ETH_BASE_PORT = 5604

CRYPTO_ALG = "xts(aes)"


REGRESSION_THRESHOLD = 0.10  # 10% drop flagged in --compare


def locate_woomera() -> str:
    return _box.require()


def ssh_cmd(host: str, password: str) -> list[str]:
    if not password:  # --password "": key auth
        return _box.ssh_argv(host, "root", batch=True)
    return [*_box.sshpass_argv(password, connect_timeout=8), f"root@{host}"]


def run_remote(
    host: str, password: str, remote_script: str, timeout: int = 60
) -> tuple[int, str]:
    """Never raises TimeoutExpired - an uncaught one here crashed this whole
    suite live (crypto's own SIGALRM only bounds a milder interruptible
    hang; a genuine kernel D-state wedge on the box, as actually observed,
    leaves the remote process stuck regardless - killing this LOCAL
    subprocess on timeout does not and cannot force-kill it, only a reboot
    of the box does. This just keeps that failure local and reported
    instead of taking down every other check in the suite with it."""
    try:
        result = subprocess.run(
            ssh_cmd(host, password) + [remote_script],
            capture_output=True,
            text=True,
            check=False,
            timeout=timeout,
        )
        return result.returncode, result.stdout + result.stderr
    except subprocess.TimeoutExpired:
        return 124, (
            f"ssh call timed out after {timeout}s - if this was the crypto "
            f"benchmark, the remote process may still be stuck (kernel D-state) "
            f"and need a reboot to clear, not just a retry"
        )


class Report:
    def __init__(self, echo: bool = True) -> None:
        self.echo = echo  # False in --idle: the terminal gets findings only
        self.checks: list[tuple[str, bool, str]] = []
        self.metrics: dict[str, float] = {}
        self.info: dict[str, str] = {}  # context for the snapshot, not judged

    def add(
        self, name: str, ok: bool, detail: str, metric: float | None = None
    ) -> None:
        self.checks.append((name, ok, detail))
        if self.echo:
            print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")
        if metric is not None:
            self.metrics[name] = metric


# ======== Ethernet ========


def _iface_ip(host: str, password: str, iface: str) -> str | None:
    rc, out = run_remote(host, password, f"ip -4 -o addr show {iface}")
    m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", out)
    return m.group(1) if rc == 0 and m else None


def _local_ip(iface: str) -> str | None:
    result = subprocess.run(
        ["ip", "-4", "-o", "addr", "show", iface],
        capture_output=True,
        text=True,
        check=False,
    )
    m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", result.stdout)
    return m.group(1) if m else None


def _dev_iface(pair: dict) -> str:
    """Preferred dev-host NIC if it has an IPv4, else one at the pair's speed."""
    if _local_ip(pair["dev_iface"]):
        return pair["dev_iface"]
    for net in sorted(Path("/sys/class/net").iterdir()):
        if not (
            net / "device"
        ).exists():  # bridges/veth report a speed too (docker0 bridge = 10000)
            continue
        try:
            speed = int((net / "speed").read_text())
        except (OSError, ValueError):
            continue
        if speed == pair.get("dev_speed") and _local_ip(net.name):
            return net.name
    return pair["dev_iface"]


def iperf_server_argv(box_ip: str, box_iface: str, port: int) -> list[str]:
    """Box-side server, bound to the port under test. The box->host leg of
    --bidir leaves through the server's socket, so only a server-side
    SO_BINDTODEVICE pins it (#315, #170 weak-host routing)."""
    return ["iperf3", "-s", "-p", str(port), "-B", box_ip, "--bind-dev", box_iface]


def iperf_client_argv(
    target: str, local_ip: str, dev_iface: str, port: int, duration: int
) -> list[str]:
    return [
        "iperf3", "-c", target, "-B", local_ip, "--bind-dev", dev_iface,
        "-p", str(port), "-t", str(duration), "-P", "4", "--bidir",
    ]  # fmt: skip


def judge_throughput(mbps: float, link_mbps: float | None) -> tuple[bool, str]:
    """Pure. A reading above the slowest link on the path did not travel the
    port under test: invalid, never a pass (#315)."""
    if link_mbps and mbps > link_mbps:
        return False, (
            f"INVALID: {mbps:.0f} Mbit/s exceeds the {link_mbps:.0f} Mb/s link - "
            f"traffic did not use the port under test"
        )
    return True, f"{mbps:.0f} Mbit/s"


def _speed_mbps(text: str) -> float | None:
    text = text.strip()
    return float(text) if text.isdigit() and int(text) > 0 else None


def _box_iface_by_mac(host: str, password: str, mac: str, fallback: str) -> str:
    """Interface name on the box that owns `mac`; names shift, MACs do not."""
    _rc, out = run_remote(
        host,
        password,
        f"for d in /sys/class/net/*; do "
        f'[ "$(cat $d/address 2>/dev/null)" = "{mac}" ] && echo ${{d##*/}}; done',
    )
    names = out.split()
    return names[0] if len(names) == 1 else fallback


def bench_eth_pair(
    host: str, password: str, pair: dict, duration: int, report: Report
) -> None:
    label = pair["label"]
    if pair.get("box_mac"):
        pair = {
            **pair,
            "box_iface": _box_iface_by_mac(
                host, password, pair["box_mac"], pair["box_iface"]
            ),
        }
    target = _iface_ip(host, password, pair["box_iface"])
    if target is None:
        report.add(f"eth {label}", False, f"couldn't get IP for {pair['box_iface']}")
        return
    dev_iface = _dev_iface(pair)  # host NIC names change across host reboots
    local_ip = _local_ip(dev_iface)
    if local_ip is None:
        report.add(
            f"eth {label}", False, f"couldn't get local IP for {pair['dev_iface']}"
        )
        return

    # A multi-homed dev host (two NICs on the same /24) can end up with a
    # stale ARP entry for the target on the interface we're about to force
    # traffic out of - seen live: iperf3 hard-bound to enp7s0 got 100%
    # packet loss with a STALE neighbor entry, while unbound traffic (which
    # picked the other NIC) worked fine; flushing that one entry fixed it
    # immediately (confirmed by a gateway ICMP redirect right after). Not a
    # box-side issue - best-effort, ignore if we lack CAP_NET_ADMIN.
    subprocess.run(
        ["sudo", "-n", "ip", "neigh", "flush", "dev", dev_iface],
        capture_output=True,
        check=False,
    )

    port = pair["port"]
    run_remote(
        host,
        password,
        f"pkill -f '^iperf3 -s -p {port}' 2>/dev/null; "
        f"nohup {shlex.join(iperf_server_argv(target, pair['box_iface'], port))} "
        f"> /root/bench-all-iperf-server-{port}.log 2>&1 & disown; echo started",
    )
    for _ in range(40):
        _rc, out = run_remote(
            host, password, f"ss -ltn | grep -q ':{port} ' && echo up"
        )
        if "up" in out:
            break
    else:
        report.add(
            f"eth {label}", False, f"iperf3 server never bound to port {port} within 2s"
        )
        return

    try:
        result = subprocess.run(
            # iperf3 has no connect timeout: a bound port with no L2 path
            # hangs in connect(); the process timeout below is the only exit.
            iperf_client_argv(target, local_ip, dev_iface, port, duration),
            capture_output=True,
            text=True,
            check=False,
            timeout=duration + 15,
        )
    except subprocess.TimeoutExpired:
        report.add(
            f"eth {label}",
            False,
            f"iperf3 client hung past {duration + 15}s - {pair['dev_iface']} likely has no "
            f"working L2 path to {target} right now (check `ip neigh` / link state)",
        )
        run_remote(host, password, f"pkill -f '^iperf3 -s -p {port}' 2>/dev/null; true")
        return
    run_remote(host, password, f"pkill -f '^iperf3 -s -p {port}' 2>/dev/null; true")

    if result.returncode != 0 or "iperf Done" not in result.stdout:
        report.add(
            f"eth {label}",
            False,
            f"iperf3 failed (rc={result.returncode}): {result.stderr[:200]}",
        )
        return

    tx = re.search(
        r"\[SUM\]\[TX-C\]\s+[\d.]+-[\d.]+\s+sec\s+[\d.]+ \wBytes\s+([\d.]+) (\w+)/sec\s+\d+\s*sender",
        result.stdout,
    )
    rx = re.search(
        r"\[SUM\]\[RX-C\]\s+[\d.]+-[\d.]+\s+sec\s+[\d.]+ \wBytes\s+([\d.]+) (\w+)/sec\s+\d+\s*sender",
        result.stdout,
    )
    if not tx or not rx:
        report.add(f"eth {label}", False, "couldn't parse iperf3 output")
        return

    def to_mbps(val: str, unit: str) -> float:
        v = float(val)
        return v * 1000 if unit.lower().startswith("g") else v

    tx_mbps = to_mbps(tx.group(1), tx.group(2))
    rx_mbps = to_mbps(rx.group(1), rx.group(2))
    _rc, box_speed = run_remote(
        host, password, f"cat /sys/class/net/{pair['box_iface']}/speed"
    )
    try:
        dev_speed = _speed_mbps(
            Path(f"/sys/class/net/{pair['dev_iface']}/speed").read_text()
        )
    except OSError:
        dev_speed = None
    speeds = [v for v in (_speed_mbps(box_speed), dev_speed) if v]
    link = min(speeds) if speeds else None
    for direction, mbps, grp in (
        ("host->box", tx_mbps, tx),
        ("box->host", rx_mbps, rx),
    ):
        ok, why = judge_throughput(mbps, link)
        report.add(
            f"eth {label} {direction}",
            ok,
            f"{grp.group(1)} {grp.group(2)}/sec" if ok else why,
            metric=mbps,
        )


def discover_usb_eth_pairs(host: str, password: str, report: Report) -> list[dict]:
    """USB-attached ethernet interfaces on the box, as bench pairs.

    Matched by driver (r8152/cdc_ether/cdc_ncm/asix/ax88179_178a) rather than
    by name: the names encode USB topology and change on a replug. Returns []
    when nothing is attached, so a run without the dock still works.
    """
    _rc, listing = run_remote(
        host,
        password,
        "for d in /sys/class/net/*/device/driver; do "
        "  i=${d%/device/driver}; i=${i#/sys/class/net/}; "
        '  echo "$i $(basename $(readlink -f $d))"; '
        "done 2>/dev/null",
    )
    usb_drivers = {"r8152", "cdc_ether", "cdc_ncm", "asix", "ax88179_178a", "usbnet"}
    found = []
    for line in (listing or "").splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[1] in usb_drivers:
            found.append(parts[0])
    found.sort()

    pairs = []
    for idx, iface in enumerate(found):
        if idx >= len(USB_ETH_DEV_IFACES):
            report.add(
                f"eth usb {iface}",
                False,
                f"no dev-host NIC left to pair against (have "
                f"{len(USB_ETH_DEV_IFACES)}: {', '.join(USB_ETH_DEV_IFACES)})",
            )
            continue
        pairs.append(
            {
                "box_iface": iface,
                "dev_iface": USB_ETH_DEV_IFACES[idx],
                "label": f"USB{idx + 1}",
                "port": USB_ETH_BASE_PORT + idx,
            }
        )
    return pairs


# ---- TX checksum offload with an IPv6 extension header (#297) ----
# End-to-end guard, not a discriminator: the core already sends IPv6 extension
# headers to software checksum for a device with NETIF_F_IPV6_CSUM
# (skb_csum_hwoffload_help(), net/core/dev.c), so this passes on a driver
# without the #297 backstop too (measured 2026-10-11, build a2e0f98-dirty: 100/100
# arrived, no "l4 protocol isn't TCP or UDP" in dmesg). It fails if a future
# change lets a header-carrying packet reach the MAC with HW checksum on.
# The box sends UDP/IPv6 datagrams with and without a hop-by-hop header; the
# receiver is this host, and UDP/IPv6 checksums are mandatory, so "arrived"
# means "checksum valid".
V6_EXTHDR_COUNT = 100  # per class; 100 x ~100 B stays inside the default 208 KiB rcvbuf
V6_HBH_HEX = "0000010400000000"  # next-hdr (kernel fills in), hdrlen 0 = 8 B, PadN(4)


def v6_sender_script(dest: str, port: int, iface: str, count: int) -> str:
    """Remote python that sends `count` plain then `count` hop-by-hop datagrams."""
    return f"""python3 - <<'PY'
import socket
s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, {iface!r}.encode())
sent = {{"ctl": 0, "hbh": 0}}
try:
    for cls in ("ctl", "hbh"):
        if cls == "hbh":
            s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_HOPOPTS, bytes.fromhex({V6_HBH_HEX!r}))
        for i in range({count}):
            s.sendto(("%s|%d|" % (cls, i)).encode() + b"x" * 40, ({dest!r}, {port}))
            sent[cls] += 1
except OSError as e:
    print("SENDERR", e)
print("SENT ctl=%d hbh=%d" % (sent["ctl"], sent["hbh"]))
PY"""


def parse_v6_sent(text: str) -> dict[str, int] | None:
    m = re.search(r"^SENT ctl=(\d+) hbh=(\d+)", text, re.M)
    return {"ctl": int(m[1]), "hbh": int(m[2])} if m else None


def judge_v6_exthdr(
    label: str, sent: dict[str, int], got: dict[str, int]
) -> list[tuple[str, bool, str]]:
    """Pure. The plain datagrams are the control: if they are lost the link is
    at fault and the extension-header result says nothing about the offload."""
    ctl_ok = sent["ctl"] > 0 and got["ctl"] == sent["ctl"]
    checks = [
        (
            f"eth {label} v6 control udp",
            ctl_ok,
            f"{got['ctl']}/{sent['ctl']} arrived",
        )
    ]
    if ctl_ok:
        checks.append(
            (
                f"eth {label} v6 hop-by-hop udp csum",
                sent["hbh"] > 0 and got["hbh"] == sent["hbh"],
                f"{got['hbh']}/{sent['hbh']} arrived (lost ones failed the checksum)",
            )
        )
    return checks


def _local_ip6(iface: str) -> str | None:
    result = subprocess.run(
        ["ip", "-6", "-o", "addr", "show", "dev", iface, "scope", "global"],
        capture_output=True,
        text=True,
        check=False,
    )
    for line in result.stdout.splitlines():
        m = re.search(r"inet6 ([0-9a-f:]+)/", line)
        if m and "temporary" not in line and "deprecated" not in line:
            return m[1]
    return None


def bench_v6_exthdr(host: str, password: str, pair: dict, report: Report) -> None:
    label = pair["label"]
    dest = _local_ip6(_dev_iface(pair))
    if dest is None:  # a dev-host NIC without IPv6 is not a driver fault
        report.info[f"eth {label} v6 exthdr"] = (
            f"skipped: no global IPv6 on {pair['dev_iface']}"
        )
        return
    sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        sock.bind((dest, pair["port"] + 100))
        sock.setblocking(False)
        # Waits for: one ssh round trip; the sends take milliseconds.
        rc, out = run_remote(
            host,
            password,
            v6_sender_script(
                dest, pair["port"] + 100, pair["box_iface"], V6_EXTHDR_COUNT
            ),
            timeout=DMA_SSH_CONNECT_S + DMA_SLACK_S,
        )
        sent = parse_v6_sent(out)
        if rc != 0 or sent is None or "SENDERR" in out:
            report.add(
                f"eth {label} v6 control udp",
                False,
                f"sender rc={rc}: {out.strip()[-200:]}",
            )
            return
        # Everything is queued in the socket by the time ssh returns (in-flight
        # time on a LAN is microseconds against an ssh round trip): drain, no wait.
        got = {"ctl": 0, "hbh": 0}
        while True:
            try:
                data, _addr = sock.recvfrom(2048)
            except BlockingIOError:
                break
            cls = data.split(b"|", 1)[0].decode(errors="replace")
            if cls in got:
                got[cls] += 1
    finally:
        sock.close()
    for name, ok, detail in judge_v6_exthdr(label, sent, got):
        report.add(name, ok, detail)


def bench_ethernet(host: str, password: str, duration: int, report: Report) -> None:
    for pair in ETH_PAIRS:
        pair = {**pair, "dev_iface": _dev_iface(pair)}
        bench_eth_pair(host, password, pair, duration, report)
        bench_v6_exthdr(host, password, pair, report)
    for pair in discover_usb_eth_pairs(host, password, report):
        bench_eth_pair(host, password, pair, duration, report)


# ======== Crypto (AF_ALG) ========

_CRYPTO_REMOTE_SCRIPT = """
import socket, os, time, json, sys, re, signal

def active_driver(alg_name):
    # Highest-priority NON-ASYNC registered driver for `alg_name`, per
    # /proc/crypto - what AF_ALG's generic-name bind resolves to on >= 7.2.
    best_driver, best_prio = None, None
    with open("/proc/crypto") as f:
        blocks = f.read().split("\\n\\n")
    for block in blocks:
        m_name = re.search(r"^name\\s*:\\s*(\\S+)", block, re.M)
        m_driver = re.search(r"^driver\\s*:\\s*(\\S+)", block, re.M)
        m_prio = re.search(r"^priority\\s*:\\s*(-?\\d+)", block, re.M)
        m_async = re.search(r"^async\\s*:\\s*(\\S+)", block, re.M)
        if not (m_name and m_driver and m_prio):
            continue
        # AF_ALG masks ASYNC drivers out (#267): al_ssm can never be the answer.
        if m_async and m_async.group(1) == "yes":
            continue
        if m_name.group(1) != alg_name:
            continue
        p = int(m_prio.group(1))
        if best_prio is None or p > best_prio:
            best_prio, best_driver = p, m_driver.group(1)
    return best_driver

class _BenchTimeout(Exception):
    pass


def _bench_alarm(signum, frame):
    raise _BenchTimeout("bench() exceeded its overall time budget")


def bench(alg_name, total_mb, chunk):
    key = os.urandom(64)  # AES-256-XTS: two 32-byte keys concatenated
    iv = os.urandom(16)
    try:
        # No settimeout() on this parent socket - confirmed live it breaks
        # accept() after ~128 calls (hangs where an untimed accept() takes
        # 33ms total for the same 128 calls). Only the per-op socket below
        # needs a timeout, to bound a single stuck encrypt operation.
        s = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET, 0)
        s.bind(("skcipher", alg_name))
        s.setsockopt(socket.SOL_ALG, socket.ALG_SET_KEY, key)
    except OSError as e:
        return {"available": False, "error": str(e)}
    buf = os.urandom(chunk)
    n = max(1, (total_mb << 20) // chunk)
    t0 = time.monotonic()
    # SIGALRM, not socket.settimeout() on `s` (see comment above - that
    # breaks accept() itself). A healthy run does ~128 accept()s in 33ms
    # per the comment above; even a slow real transfer at 32MB/50MBps
    # software-AES worst case is under a second. 15s is generous headroom
    # over that, bounding the documented "accept() gets pathologically
    # slow" case.
    #
    # Does NOT and cannot rescue a genuine kernel D-state (uninterruptible)
    # hang - a queued signal is not delivered until the blocking syscall
    # itself returns, which is the definition of D-state. That did happen
    # live (20+ min stuck, only cleared by a reboot) - the real backstop
    # for that is the caller's own ssh-level subprocess timeout (now also
    # fails gracefully instead of crashing the whole suite - see
    # run_remote()), not this alarm. If it recurs, expect this alarm to
    # NOT fire and the outer timeout to be what actually ends it.
    old_handler = signal.signal(signal.SIGALRM, _bench_alarm)
    signal.alarm(15)
    try:
        for _ in range(n):
            op, _ = s.accept()
            op.settimeout(10)
            sent = op.sendmsg(
                [buf],
                [(socket.SOL_ALG, socket.ALG_SET_OP, socket.ALG_OP_ENCRYPT.to_bytes(4, "little")),
                 (socket.SOL_ALG, socket.ALG_SET_IV, (len(iv)).to_bytes(4, "little") + iv)],
            )
            # sendmsg() on an AF_ALG op socket silently accepts less than
            # the whole buffer once past some per-op limit (seen live: a
            # 4MB send only queued 208KB, no error, and a following recv()
            # for the rest just hangs forever - no length check here means
            # a chunk that's too big for this kernel goes undetected until
            # it hangs the whole run). `chunk` must stay within whatever
            # that limit is (confirmed working at 128KB).
            if sent != chunk:
                raise OSError(f"sendmsg only queued {sent} of {chunk} bytes - chunk too large for this kernel's AF_ALG limit")
            op.recv(chunk)
            op.close()
    except (OSError, socket.timeout, _BenchTimeout) as e:
        s.close()
        return {"available": True, "error": f"op failed: {e}"}
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, old_handler)
    dt = time.monotonic() - t0
    s.close()
    mb_done = (n * chunk) / (1 << 20)
    return {
        "available": True,
        "mb_per_sec": mb_done / dt,
        "seconds": dt,
        "mb": mb_done,
        "driver": active_driver(alg_name),
    }

alg_name = sys.argv[1]
total_mb = int(sys.argv[2])
chunk = 128 << 10  # 128KB - confirmed the largest size this kernel's AF_ALG
                    # skcipher accepts in one sendmsg (see the check above;
                    # 4MB silently truncated to 208KB with no error)
print(json.dumps(bench(alg_name, total_mb, chunk)))
"""


def bench_crypto(host: str, password: str, total_mb: int, report: Report) -> None:
    payload = base64.b64encode(_CRYPTO_REMOTE_SCRIPT.encode()).decode()
    cmd = (
        f"echo {payload} | base64 -d > /tmp/_bench_crypto.py && "
        f"python3 /tmp/_bench_crypto.py '{CRYPTO_ALG}' {total_mb}; "
        "rm -f /tmp/_bench_crypto.py"
    )
    rc, out = run_remote(host, password, cmd, timeout=120)
    if rc != 0:
        report.add("crypto", False, f"remote script failed (rc={rc}): {out[:300]}")
        return
    try:
        r = json.loads(out.strip().splitlines()[-1])
    except (json.JSONDecodeError, IndexError):
        report.add("crypto", False, f"couldn't parse output: {out[:300]}")
        return
    if not r.get("available"):
        report.add(f"crypto {CRYPTO_ALG}", False, r.get("error", "not available"))
    elif "mb_per_sec" in r:
        report.add(
            f"crypto {CRYPTO_ALG} [{r['driver']}]",
            True,
            f"{r['mb_per_sec']:.1f} MB/s ({r['mb']:.1f}MB in {r['seconds']:.2f}s)",
            metric=r["mb_per_sec"],
        )
    else:
        report.add(f"crypto {CRYPTO_ALG}", False, r.get("error", "op failed"))


def parse_7z_total(text: str) -> int | None:
    for line in reversed(text.splitlines()):
        if line.startswith("Tot:"):
            return int(line.split()[-1])
    return None


def bench_cpu(host: str, password: str, report: Report) -> None:
    # `7z b 1` takes 83 s on 4 cores at 2000 MHz; limit 1.25x = 105 s
    rc, out = run_remote(host, password, "7z b 1", timeout=105)
    mips = parse_7z_total(out)
    if mips is None:
        report.add("cpu 7z", False, f"rc={rc} no Tot line: {out.strip()[-200:]}")
        return
    report.add("cpu 7z", True, f"{mips} MIPS total, 4 threads", metric=mips)


# ======== Disk / USB (hdparm -t --direct) ========


def _hdparm_direct(
    host: str, password: str, dev: str
) -> tuple[bool, str, float | None]:
    rc, out = run_remote(host, password, f"hdparm -t --direct /dev/{dev}", timeout=30)
    m = re.search(r"=\s*([\d.]+)\s*MB/sec", out)
    if rc != 0 or not m:
        return False, out.strip().splitlines()[-1] if out.strip() else f"rc={rc}", None
    mbps = float(m.group(1))
    return True, f"{mbps:.1f} MB/sec", mbps


def _usb_link_mbps(host: str, password: str, dev: str) -> float | None:
    """Negotiated USB speed (Mb/s) of the device's usb_device node: SuperSpeed
    is 5000; behind a USB 2.0 hub it caps at 480 whatever the bridge can do."""
    walk = (
        f"p=$(readlink -f /sys/block/{dev}); "
        'while [ "$p" != / ]; do '
        '[ -f "$p/speed" ] && [ -f "$p/idVendor" ] && { cat "$p/speed"; break; }; '
        'p=$(dirname "$p"); done'
    )
    rc, out = run_remote(host, password, walk, timeout=DMA_SSH_CONNECT_S + DMA_SLACK_S)
    try:
        return float(out.strip().splitlines()[-1]) if rc == 0 and out.strip() else None
    except ValueError:
        return None


def _box_disks(host: str, password: str, tran: str) -> tuple[str, ...]:
    """Box disks on transport `tran` (sata/usb), by lsblk - sdX letters move."""
    rc, out = run_remote(host, password, "lsblk -dno NAME,TRAN", timeout=20)
    return tuple(
        f[0] for f in (ln.split() for ln in out.splitlines()) if f[1:] == [tran]
    )


def bench_disks(
    host: str, password: str, devices: tuple[str, ...], label: str, report: Report
) -> None:
    if not devices and label == "sata":  # USB disks are optional
        report.add(f"{label} disks", False, "none found by lsblk")
    for dev in devices:
        ok, detail, mbps = _hdparm_direct(host, password, dev)
        report.add(f"{label} {dev}", ok, detail, metric=mbps)
        if label == "usb":
            link = _usb_link_mbps(host, password, dev)
            if link is not None:
                report.add(
                    f"{label} {dev} link",
                    True,
                    f"{link:.0f} Mb/s negotiated",
                    metric=link,
                )


# ======== USB storage (fio --direct=1; read-only unless --usb-fio-write) ========

# Per-job fio runtime. Expected: 10 s time_based + ~2 s open/teardown; a stuck
# ssh/fio is killed at runtime + FIO_SLACK_S (1.5x), logged as FAIL with the limit.
FIO_RUNTIME_S = 10
FIO_SLACK_S = 5
# Write jobs touch only the first FIO_WRITE_SIZE of the allow-listed USB SSD.
FIO_WRITE_SIZE = "1G"
# (label, fio rw, bs, iodepth, is_write)
FIO_READ_JOBS = (
    ("seq-read-1M-qd1", "read", "1M", 1, False),
    ("seq-read-1M-qd32", "read", "1M", 32, False),
    ("randread-4k-qd1", "randread", "4k", 1, False),
    ("randread-4k-qd32", "randread", "4k", 32, False),
)
FIO_WRITE_JOBS = (
    ("seq-write-1M-qd32", "write", "1M", 32, True),
    ("randwrite-4k-qd1", "randwrite", "4k", 1, True),
    ("randwrite-4k-qd32", "randwrite", "4k", 32, True),
)
USB_FIO_LSBLK = (
    "lsblk -J -b -o NAME,PATH,TRAN,MODEL,VENDOR,SERIAL,SIZE,TYPE,ROTA,"
    "MOUNTPOINTS,DISC-GRAN,DISC-MAX"
)
# Per USB disk: walk /sys/block/<d> up to its usb_device; the interface dir on
# the way (`1-1:1.0`) names the bound driver (uas / usb-storage).
USB_FIO_PROBE = (
    "echo @@lsblk; " + USB_FIO_LSBLK + "; echo @@lsusb; lsusb -t; echo @@sys; "
    "for d in $(lsblk -dno NAME,TRAN | awk '$2==\"usb\"{print $1}'); do "
    "p=$(readlink -f /sys/block/$d); i=; "
    'while [ "$p" != / ]; do '
    'case "$(basename $p)" in *:*) i=$p;; esac; '
    '[ -f "$p/idVendor" ] && { '
    'drv=-; [ -n "$i" ] && [ -L "$i/driver" ] && drv=$(basename $(readlink -f $i/driver)); '
    'echo "SYS $d $(cat $p/idVendor) $(cat $p/idProduct) $(cat $p/speed) $drv '
    '$(cat $p/busnum) $(cat $p/devnum)"; break; }; '
    'p=$(dirname "$p"); done; done'
)
_LSUSB_BUS = re.compile(r"^/:\s+Bus (\d+)\.Port")
_LSUSB_IF = re.compile(r"Dev (\d+), If \d+, Class=([^,]+), Driver=([^,]+), ([\d.]+)M")


def parse_lsusb_t(text: str) -> list[dict]:
    """Mass-storage interfaces from `lsusb -t`: bus, dev, driver, speed (Mb/s)."""
    out, bus = [], None
    for line in text.splitlines():
        if m := _LSUSB_BUS.match(line):
            bus = int(m.group(1))
        elif (m := _LSUSB_IF.search(line)) and m.group(2) == "Mass Storage":
            out.append(
                {
                    "bus": bus,
                    "dev": int(m.group(1)),
                    "driver": m.group(3),
                    "speed": float(m.group(4)),
                }
            )
    return out


def parse_usb_sys(text: str) -> dict[str, dict]:
    """`SYS name vid pid speed driver bus dev` lines -> {name: {...}}."""
    out = {}
    for line in text.splitlines():
        f = line.split()
        if len(f) == 8 and f[0] == "SYS":
            out[f[1]] = {
                "vidpid": f"{f[2]}:{f[3]}",
                "speed": float(f[4]),
                "driver": None if f[5] == "-" else f[5],
                "bus": int(f[6]),
                "dev": int(f[7]),
            }
    return out


def usb_transport(sysinfo: dict, lsusb: list[dict]) -> dict:
    """sysfs record, driver/speed filled from `lsusb -t` (bus+dev) when sysfs lacks them."""
    rec = dict(sysinfo)
    for e in lsusb:
        if (e["bus"], e["dev"]) == (rec["bus"], rec["dev"]):
            rec["driver"] = rec["driver"] or e["driver"]
            rec["lsusb_driver"] = e["driver"]
    return rec


def _num(v) -> int:
    try:
        return int(v)
    except (TypeError, ValueError):
        return 0


def lsblk_disks(lsblk: dict) -> list[dict]:
    return [d for d in lsblk.get("blockdevices", []) if d.get("type") == "disk"]


def trim_supported(d: dict) -> bool:
    """UNMAP/TRIM reaches the device when lsblk -D shows a non-zero DISC-MAX."""
    return _num(d.get("disc-max")) > 0


def bot_quirk_hint(vidpid: str) -> str:
    return f"usb-storage.quirks={vidpid}:u"


def fio_cmd(dev_path: str, rw: str, bs: str, qd: int, runtime: int, write: bool) -> str:
    """One fio job on the raw device. Reads carry --readonly (fio refuses any write)."""
    parts = [
        "fio --name=usbfio",
        f"--filename={dev_path}",
        "--direct=1 --ioengine=libaio --group_reporting",
        f"--rw={rw} --bs={bs} --iodepth={qd}",
        f"--runtime={runtime} --time_based --output-format=json",
    ]
    parts.append(f"--size={FIO_WRITE_SIZE}" if write else "--readonly")
    return " ".join(parts)


def parse_fio_json(text: str, write: bool = False) -> dict | None:
    """{mbps, iops, clat_us} of the first job; None when there is no JSON/job."""
    start = text.find("{")
    if start < 0:
        return None
    try:
        data = json.JSONDecoder().raw_decode(text[start:])[0]
        side = data["jobs"][0]["write" if write else "read"]
        return {
            "mbps": side["bw_bytes"] / 1e6,
            "iops": float(side["iops"]),
            "clat_us": side["clat_ns"]["mean"] / 1e3,
        }
    except (ValueError, KeyError, IndexError, TypeError):
        return None


def sata_reference(disks: list[dict]) -> dict | None:
    """The SATA SSD to compare against: first non-rotational SATA disk."""
    for d in disks:
        if d.get("tran") == "sata" and str(d.get("rota")).lower() in ("0", "false"):
            return d
    return None


def _usb_ssd_guard():
    """usb-ssd.py's guard + allow-list (imported, not copied)."""
    import importlib.util

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    spec = importlib.util.spec_from_file_location(
        "usb_ssd", Path(__file__).resolve().parent / "usb-ssd.py"
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod, mod.load_devices()


def _fio_jobs(
    host: str, password: str, d: dict, tag: str, jobs, runtime: int, report: Report
) -> None:
    for label, rw, bs, qd, write in jobs:
        rc, out = run_remote(
            host,
            password,
            fio_cmd(d["path"], rw, bs, qd, runtime, write),
            timeout=runtime + FIO_SLACK_S,
        )
        name = f"usbfio {tag} {label}"
        if rc == 124:
            report.add(name, False, f"{out} (limit {runtime + FIO_SLACK_S}s)")
            continue
        r = parse_fio_json(out, write)
        if rc != 0 or r is None:
            tail = out.strip().splitlines()[-1] if out.strip() else f"rc={rc}"
            report.add(name, False, f"fio failed: {tail}")
            continue
        report.add(
            name,
            True,
            f"{r['mbps']:.1f} MB/s {r['iops']:.0f} iops clat {r['clat_us']:.0f} us",
            metric=r["mbps"] if bs == "1M" else r["iops"],
        )


def bench_usb_fio(
    host: str,
    password: str,
    report: Report,
    runtime: int = FIO_RUNTIME_S,
    write: bool = False,
) -> None:
    rc, out = run_remote(host, password, USB_FIO_PROBE, timeout=30)
    sec = parse_sections(out)
    try:
        disks = lsblk_disks(json.loads(sec.get("lsblk", "")))
    except json.JSONDecodeError:
        report.add("usbfio probe", False, f"no lsblk JSON (rc={rc})")
        return
    # SATA SSD reference: same read-only jobs.
    ref = sata_reference(disks)
    if ref is None:
        report.add("usbfio sata", True, "SKIP: no non-rotational SATA disk to compare")
    else:
        tag = "sata-" + re.sub(r"\W+", "_", (ref.get("model") or ref["name"]).strip())
        _fio_jobs(host, password, ref, tag, FIO_READ_JOBS, runtime, report)
    usb = [d for d in disks if d.get("tran") == "usb"]
    if not usb:
        report.add(
            "usbfio usb", True, "SKIP: no USB mass-storage disk attached (TRAN=usb)"
        )
        return
    sysinfo = parse_usb_sys(sec.get("sys", ""))
    lsusb = parse_lsusb_t(sec.get("lsusb", ""))
    us, dev = _usb_ssd_guard() if write else (None, None)
    for d in usb:
        s = sysinfo.get(d["name"])
        t = usb_transport(s, lsusb) if s else None
        vidpid = t["vidpid"] if t else d["name"]
        tag = f"usb {vidpid}"
        drv = (t or {}).get("driver") or "unknown"
        detail = (
            f"{d['name']} {vidpid} {(t or {}).get('speed', 0):.0f}M driver={drv} "
            f"trim={'yes' if trim_supported(d) else 'no'}"
        )
        report.add(f"usbfio {tag} link", True, detail, metric=(t or {}).get("speed"))
        report.info[f"usbfio {tag}"] = detail
        if t and drv == "uas":
            report.add(
                f"usbfio {tag} bot-rerun",
                True,
                f"force BOT: add `{bot_quirk_hint(vidpid)}` to the kernel cmdline "
                "(reboot; not done here), re-run, then --compare the two snapshots",
            )
        _fio_jobs(host, password, d, tag, FIO_READ_JOBS, runtime, report)
        if write:
            errs = us.check_target(d, dev)
            if errs:
                report.add(
                    f"usbfio {tag} write",
                    False,
                    f"REFUSED, not the allow-listed USB SSD: {'; '.join(errs)}",
                )
            else:
                _fio_jobs(host, password, d, tag, FIO_WRITE_JOBS, runtime, report)


# ======== Pool fio + NFS (opt-in, never --idle) ========
# Only ever touches <pool>/bench (own datasets, destroyed afterwards) and one
# temporary NFS share on <pool>/bench/nfs. Never other datasets or shares.
POOL_FIO_SIZE = "8G"  # > 2x RAM (3.9 GB box): ARC cannot serve the reads
POOL_FIO_RUNTIME_S = 30
POOL_FIO_SLACK_S = 15
POOL_FIO_LAYOUT_LIMIT_S = 300  # 8G sequential write; limit = 1.25x a 25 MB/s floor
NFS_FIO_LAYOUT_LIMIT_S = 400  # same file over NFS, 1.25x a 20 MB/s floor
# (label, rw, bs, qd, is_write, dataset)
POOL_FIO_JOBS = (
    ("seq-write-1M-qd1", "write", "1M", 1, True, "seq"),
    ("seq-write-1M-qd16", "write", "1M", 16, True, "seq"),
    ("seq-read-1M-qd1", "read", "1M", 1, False, "seq"),
    ("seq-read-1M-qd16", "read", "1M", 16, False, "seq"),
    ("randread-4k-qd1", "randread", "4k", 1, False, "rnd"),
    ("randread-4k-qd32", "randread", "4k", 32, False, "rnd"),
    ("randwrite-4k-qd1", "randwrite", "4k", 1, True, "rnd"),
    ("randwrite-4k-qd32", "randwrite", "4k", 32, True, "rnd"),
)
NFS_FIO_JOBS = (
    ("seq-read-1M-qd16", "read", "1M", 16, False),
    ("seq-write-1M-qd16", "write", "1M", 16, True),
    ("randread-4k-qd1", "randread", "4k", 1, False),
    ("randread-4k-qd32", "randread", "4k", 32, False),
)


def pool_fio_cmd(
    path: str, rw: str, bs: str, qd: int, runtime: int | None, size: str = POOL_FIO_SIZE
) -> str:
    """fio on a file; incompressible data (lz4 must not flatter it). O_DIRECT
    (ZFS 2.3+ Direct IO) bypasses ARC. runtime None = untimed layout pass."""
    parts = [
        "fio --name=poolfio",
        f"--filename={path} --size={size}",
        "--direct=1 --ioengine=libaio --group_reporting",
        f"--rw={rw} --bs={bs} --iodepth={qd}",
        "--refill_buffers --buffer_compress_percentage=0 --randrepeat=0",
        "--output-format=json",
    ]
    if runtime is not None:
        parts.append(f"--runtime={runtime} --time_based")
    return " ".join(parts)


def parse_cpu_busy(text: str) -> float | None:
    """Whole-system busy % (not idle, not iowait) between two `@@cpu0/@@cpu1`
    lines carrying /proc/stat's aggregate `cpu` line."""
    vals = []
    for tag in ("@@cpu0", "@@cpu1"):
        m = re.search(rf"^{tag} cpu\s+([\d ]+)$", text, re.M)
        if not m:
            return None
        vals.append([int(x) for x in m.group(1).split()])
    if len(vals[0]) < 5 or len(vals[0]) != len(vals[1]):
        return None
    d = [b - a for a, b in zip(*vals)]
    total = sum(d[:8])
    if total <= 0:
        return None
    return 100.0 * (total - d[3] - d[4]) / total


def _with_cpu(cmd: str) -> str:
    return f'echo "@@cpu0 $(head -1 /proc/stat)"; {cmd}; echo; echo "@@cpu1 $(head -1 /proc/stat)"'


def parse_fio_cpu_json(text: str, write: bool) -> dict | None:
    r = parse_fio_json(text, write)
    if r is not None:
        r["cpu_busy"] = parse_cpu_busy(text)
    return r


def _pool_job(
    run,
    tag: str,
    label: str,
    cmd: str,
    write: bool,
    limit: int,
    bs: str,
    report: Report,
) -> None:
    rc, out = run(_with_cpu(cmd), limit)
    name = f"{tag} {label}"
    if rc == 124:
        report.add(name, False, f"{out} (limit {limit}s)")
        return
    r = parse_fio_cpu_json(out, write)
    if rc != 0 or r is None:
        tail = out.strip().splitlines()[-1] if out.strip() else f"rc={rc}"
        report.add(name, False, f"fio failed: {tail}")
        return
    cpu = f" cpu {r['cpu_busy']:.0f}%" if r["cpu_busy"] is not None else ""
    report.add(
        name,
        True,
        f"{r['mbps']:.1f} MB/s {r['iops']:.0f} iops clat {r['clat_us']:.0f} us{cpu}",
        metric=r["mbps"] if bs == "1M" else r["iops"],
    )


def bench_pool_fio(
    host: str,
    password: str,
    report: Report,
    pool: str,
    runtime: int = POOL_FIO_RUNTIME_S,
    size: str = POOL_FIO_SIZE,
) -> None:
    root = f"{pool}/bench"
    mnt = f"/mnt/{root}"
    tag = f"poolfio {pool}"
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    rc, out = run(f"zfs list -H -o name {root} 2>&1", 15)
    if rc == 0:
        report.add(
            tag, False, f"{root} already exists; refusing to reuse or destroy it"
        )
        return
    rc, out = run(
        f"zfs create -o compression=lz4 -o recordsize=1M {root} && "
        f"zfs create -o recordsize=1M {root}/seq && "
        f"zfs create -o recordsize=16K {root}/rnd && "
        f"zpool get -H -o value ashift {pool}; zfs get -H -o value compression {root}/seq",
        60,
    )
    if rc != 0:
        report.add(tag, False, f"dataset create failed: {out.strip()[-200:]}")
        run(f"zfs destroy -r {root}", 60)
        return
    report.info[tag] = (
        f"{root}/seq recordsize=1M, {root}/rnd recordsize=16K, size {size}"
    )
    try:
        laid: set[str] = set()
        for label, rw, bs, qd, write, ds in POOL_FIO_JOBS:
            path = f"{mnt}/{ds}/f"
            if ds not in laid:
                laid.add(ds)
                rc, out = run(
                    pool_fio_cmd(path, "write", "1M", 16, None, size),
                    POOL_FIO_LAYOUT_LIMIT_S,
                )
                if rc != 0:
                    report.add(
                        f"{tag} layout-{ds}", False, f"rc={rc} {out.strip()[-200:]}"
                    )
                    continue
            _pool_job(
                run,
                tag,
                label,
                pool_fio_cmd(path, rw, bs, qd, runtime, size),
                write,
                runtime + POOL_FIO_SLACK_S,
                bs,
                report,
            )
    finally:
        rc, out = run(f"zfs destroy -r {root}", 120)
        report.add(
            f"{tag} cleanup",
            rc == 0,
            f"zfs destroy -r {root}: rc={rc} {out.strip()[-120:]}",
        )


POOL_CRYPT_BYTES = 4 << 30
POOL_CRYPT_SRC = "/var/tmp/bench-crypt-4g.bin"
# whole-run limit = 3x the slowest measured case (aes-256-gcm generic C, 31 MB/s = 138 s, #368);
# on expiry the ssh call returns 124 and the mode is reported FAIL
POOL_CRYPT_LIMIT_S = 420
POOL_CRYPT_PASS = "awto-bench-crypt-test"  # throwaway datasets only
POOL_CRYPT_MODES = (
    ("off", ""),
    ("gcm", "-o encryption=aes-256-gcm -o keyformat=passphrase -o keylocation=prompt"),
    ("ccm", "-o encryption=aes-256-ccm -o keyformat=passphrase -o keylocation=prompt"),
)


def parse_dd_mbps(text: str) -> float | None:
    """MB/s (1e6) from GNU dd's summary line: '<bytes> bytes (...) copied, <s> s, ...'."""
    m = re.search(r"^(\d+) bytes .*?copied, ([\d.]+) s", text, re.M)
    if not m or float(m.group(2)) <= 0:
        return None
    return int(m.group(1)) / float(m.group(2)) / 1e6


def bench_pool_crypt(host: str, password: str, report: Report, pool: str) -> None:
    root = f"{pool}/benchcrypt"
    tag = f"poolcrypt {pool}"
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    rc, out = run(f"zfs list -H -o name {root} 2>&1", 15)
    if rc == 0:
        report.add(
            tag, False, f"{root} already exists; refusing to reuse or destroy it"
        )
        return
    rc, out = run(
        "cat /sys/module/zfs/parameters/icp_aes_impl /sys/module/zfs/parameters/icp_gcm_impl",
        15,
    )
    report.info[tag + " impl"] = (
        " | ".join(out.split("\n")[:2]) if rc == 0 else "unknown"
    )
    # the source file is made once; reading it back first keeps disk reads out of the timing
    rc, out = run(
        f'test "$(stat -c %s {POOL_CRYPT_SRC} 2>/dev/null)" = {POOL_CRYPT_BYTES} || '
        f"head -c {POOL_CRYPT_BYTES} /dev/urandom > {POOL_CRYPT_SRC}; cat {POOL_CRYPT_SRC} > /dev/null",
        POOL_CRYPT_LIMIT_S,
    )
    if rc != 0:
        report.add(tag, False, f"source file: rc={rc} {out.strip()[-200:]}")
        return
    rc, out = run(f"zfs create -o compression=off -o recordsize=1M {root}", 30)
    if rc != 0:
        report.add(tag, False, f"parent create failed: {out.strip()[-200:]}")
        return
    try:
        for mode, opts in POOL_CRYPT_MODES:
            ds = f"{root}/{mode}"
            rc, out = run(
                f"printf '%s\\n' '{POOL_CRYPT_PASS}' | zfs create -o compression=off -o recordsize=1M {opts} {ds}",
                60,
            )
            name = f"{tag} {mode} write"
            if rc != 0:
                report.add(name, False, f"create failed: {out.strip()[-200:]}")
                continue
            rc, out = run(
                _with_cpu(
                    f"dd if={POOL_CRYPT_SRC} of=/mnt/{ds}/f bs=1M conv=fsync 2>&1"
                ),
                POOL_CRYPT_LIMIT_S,
            )
            mbps, cpu = parse_dd_mbps(out), parse_cpu_busy(out)
            if rc != 0 or mbps is None:
                report.add(
                    name,
                    False,
                    f"dd failed rc={rc}: {out.strip()[-200:]} (limit {POOL_CRYPT_LIMIT_S}s)",
                )
                continue
            report.add(
                name,
                True,
                f"{mbps:.1f} MB/s" + (f" cpu {cpu:.0f}%" if cpu is not None else ""),
                metric=mbps,
            )
            run(f"rm -f /mnt/{ds}/f", 60)
    finally:
        rc, out = run(f"zfs destroy -r {root}", 180)
        report.add(
            f"{tag} cleanup",
            rc == 0,
            f"zfs destroy -r {root}: rc={rc} {out.strip()[-120:]}",
        )


# ======== Btrfs RAID1 mirror (opt-in, never --idle) ========
# Benchmarks a mounted btrfs test fs. The destructive step (wipe + mkfs) is
# explicit: --btrfs-config + --btrfs-serials A B + --i-accept-wipe, by-id serials only.
BTRFS_MNT = "/srv/mirror"  # fstab by UUID, scripts/fedora-shares.py
BTRFS_MODEL = "WD82PURZ"
# never wiped: ST6000VX001, Samsung 850 EVO (root), Cruzer, mirror pair sda+sdb (music data)
BTRFS_PROTECTED = (
    "WCT3LCS1",
    "S21BNXAG501763W",
    "20054862301644D34A3D",
    "VGG8B0LG",
    "VGG8ASZG",
)
BTRFS_CSUMS = ("crc32c", "xxhash", "sha256", "blake2b")
BTRFS_SIZE = "8G"  # > 2x RAM (3.9 GB)
BTRFS_RUNTIME_S = 30
BTRFS_WRITE_LIMIT_S = 420  # 8G at a 20 MB/s floor
BTRFS_MKFS_LIMIT_S = 120  # mkfs + 4 MiB zeroing on two disks: seconds
BTRFS_CRYPT_MAP = "btcrypt"
BTRFS_JOBS = (
    ("seq-write-1M", "write", "1M", 4, True, None),
    ("seq-read-1M", "read", "1M", 4, False, BTRFS_RUNTIME_S),
    ("randread-4k", "randread", "4k", 16, False, BTRFS_RUNTIME_S),
    ("randwrite-4k", "randwrite", "4k", 16, True, BTRFS_RUNTIME_S),
)


def btrfs_resolve(host: str, password: str, serials: list[str]) -> list[str]:
    """by-id path per serial; raises RuntimeError unless each is an unmounted,
    unprotected WD82PURZ that is not `/`."""
    if not 1 <= len(serials) <= 2 or len(set(serials)) != len(serials):
        raise RuntimeError("need one or two distinct serials")
    rc, out = run_remote(
        host,
        password,
        "lsblk -J -o NAME,PATH,SERIAL,MODEL,MOUNTPOINTS,FSTYPE,TYPE",
        timeout=30,
    )
    if rc != 0:
        raise RuntimeError(f"lsblk failed: {out[-200:]}")
    tree = json.loads(out[out.find("{") :])["blockdevices"]
    paths = []
    for s in serials:
        if s in BTRFS_PROTECTED:
            raise RuntimeError(f"{s} is protected")
        d = next((x for x in tree if x.get("serial") == s), None)
        if d is None or BTRFS_MODEL not in (d.get("model") or ""):
            raise RuntimeError(f"{s}: no {BTRFS_MODEL} disk with that serial")
        stack, mounts = [d], []
        while stack:
            n = stack.pop()
            mounts += [m for m in (n.get("mountpoints") or []) if m]
            stack += n.get("children") or []
        if mounts:
            raise RuntimeError(f"{s}: mounted/in use at {mounts}")
        rc, p = run_remote(host, password, f"ls /dev/disk/by-id/ata-*_{s}", timeout=15)
        paths.append(p.split()[0] if rc == 0 and p.strip() else d["path"])
    return paths


def _btrfs_wipe_script(dev: str) -> str:
    """Zero first/last 4 MiB of every partition then the disk (ZFS labels sit at
    both ends); blkdiscard is not for HDD."""
    return f"""set -e
D=$(readlink -f {dev})
for p in $(lsblk -nlo PATH "$D" | tail -n +2) "$D"; do
  sz=$(blockdev --getsz "$p")
  wipefs -a "$p" >/dev/null
  dd if=/dev/zero of="$p" bs=1M count=4 oflag=direct status=none
  dd if=/dev/zero of="$p" bs=512 seek=$((sz-8192)) count=8192 oflag=direct status=none
done
partprobe "$D" || true
udevadm settle
"""


def btrfs_mkfs(
    host: str,
    password: str,
    serials: list[str],
    csum: str,
    mopts: str,
    report: Report,
    crypt: str = "",
) -> bool:
    """Unmount, wipe the two named disks, mkfs.btrfs RAID1 --csum, mount at
    BTRFS_MNT. crypt = dm-crypt cipher spec under each disk ("" = none)."""
    tag = f"btrfs-mkfs {csum}"
    run_remote(  # our own previous test mount must not trip the in-use guard
        host,
        password,
        f"umount {BTRFS_MNT} 2>/dev/null; "
        f"for m in {BTRFS_CRYPT_MAP}0 {BTRFS_CRYPT_MAP}1; do dmsetup remove $m 2>/dev/null; done; true",
        timeout=60,
    )
    try:
        devs = btrfs_resolve(host, password, serials)
    except RuntimeError as e:
        report.add(tag, False, f"REFUSED: {e}")
        return False
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    rc, out = run("lsblk -o NAME,SIZE,MODEL,SERIAL,MOUNTPOINTS,FSTYPE", 30)
    log_line(f"btrfs-mkfs targets {serials} -> {devs}\n{out}")
    members = devs
    script = "".join(_btrfs_wipe_script(d) for d in devs)
    if crypt:
        key = secrets.token_hex(64)  # throwaway: xts-aes 512-bit
        for i, d in enumerate(devs):
            script += (
                f'dmsetup create {BTRFS_CRYPT_MAP}{i} --table "0 $(blockdev --getsz $(readlink -f {d})) '
                f'crypt {crypt} {key} 0 $(readlink -f {d}) 0"\n'
            )
        members = [f"/dev/mapper/{BTRFS_CRYPT_MAP}{i}" for i in range(2)]
    script += (
        f"mkfs.btrfs -f -L btrfs-test -d raid1 -m raid1 --csum {csum} {' '.join(members)}\n"
        f"mkdir -p {BTRFS_MNT}\n"
        f"mount -o noatime{',' + mopts if mopts else ''} {members[0]} {BTRFS_MNT}\n"
    )
    rc, out = run("set -e\n" + script, BTRFS_MKFS_LIMIT_S)
    ok = rc == 0
    rc2, after = run("lsblk -o NAME,SIZE,SERIAL,MOUNTPOINTS,FSTYPE", 30)
    log_line(f"btrfs-mkfs after:\n{after}")
    report.add(
        tag,
        ok,
        f"{serials} csum={csum} opts={mopts or '-'} crypt={crypt or '-'}"
        + ("" if ok else f" failed rc={rc}: {out.strip()[-200:]}"),
    )
    return ok


def btrfs_fio_cmd(
    path: str,
    rw: str,
    bs: str,
    qd: int,
    runtime: int | None,
    compress_pct: int,
    direct: int = 1,
) -> str:
    parts = [
        "fio --name=btrfsfio",
        f"--filename={path} --size={BTRFS_SIZE}",
        f"--direct={direct} --ioengine=libaio --group_reporting --end_fsync=1",
        # fio's default fallocate makes prealloc extents, which btrfs never compresses
        "--fallocate=none" if direct == 0 else "--fallocate=posix",
        f"--rw={rw} --bs={bs} --iodepth={qd}",
        (
            "--zero_buffers"
            if compress_pct == 100
            else f"--refill_buffers --buffer_compress_percentage={compress_pct}"
        )
        + " --randrepeat=0",
        "--output-format=json",
    ]
    if runtime is not None:
        parts.append(f"--runtime={runtime} --time_based")
    return " ".join(parts)


def _btrfs_fs_label(
    host: str, password: str, mnt: str = BTRFS_MNT
) -> tuple[str | None, str]:
    """(label, detail) of the btrfs mounted at `mnt`, None if absent."""
    rc, out = run_remote(
        host,
        password,
        f"findmnt -n -o FSTYPE,SOURCE,OPTIONS {mnt}",
        timeout=15,
    )
    parts = out.split()
    if rc != 0 or len(parts) < 3 or parts[0] != "btrfs":
        return None, out.strip()
    rc, sb = run_remote(
        host,
        password,
        f"btrfs inspect-internal dump-super {parts[1]} | grep -E '^csum_type'",
        timeout=15,
    )
    m = re.search(r"\((\w+)\)", sb)
    csum = m.group(1).lower() if m else "?"
    opts = parts[2]
    lab = csum
    if "nodatasum" in opts:
        lab += "+nodatasum"
    mc = re.search(r"compress(?:-force)?=([\w:]+)", opts)
    if mc:
        lab += "+" + mc.group(1).replace(":", "")
    if "/dev/mapper/" in parts[1]:
        lab += "+crypt"
    return lab, f"{parts[1]} {opts}"


def bench_btrfs(
    host: str,
    password: str,
    report: Report,
    data: str = "incompressible",
    runtime: int = BTRFS_RUNTIME_S,
    buffered: bool = False,
    mnt: str = BTRFS_MNT,
) -> None:
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    label, detail = _btrfs_fs_label(host, password, mnt)
    if label is None:
        report.add(
            "btrfs-mirror",
            True,
            f"SKIP: no btrfs mounted at {mnt} ({detail}); "
            "make one with --btrfs-config C --btrfs-serials A B --i-accept-wipe",
        )
        return
    # btrfs O_DIRECT never compresses: compression runs need --btrfs-buffered
    direct = 0 if buffered else 1
    tag = f"btrfs {label} {data[:6]}" + (" buf" if buffered else "")
    if mnt != BTRFS_MNT:
        tag += f" {mnt.rsplit('/', 1)[-1]}"
    pct = 0 if data == "incompressible" else 100  # 100 = zero-filled, upper bound
    report.info[tag] = detail
    path = f"{mnt}/fio.dat"
    try:
        for name, rw, bs, qd, write, rt in BTRFS_JOBS:
            if not write:
                run("sync; echo 3 > /proc/sys/vm/drop_caches", 60)
            _pool_job(
                run,
                tag,
                name,
                btrfs_fio_cmd(
                    path, rw, bs, qd, rt if rt is None else runtime, pct, direct
                ),
                write,
                BTRFS_WRITE_LIMIT_S if rt is None else runtime + POOL_FIO_SLACK_S + 60,
                bs,
                report,
            )
            if name == "seq-write-1M":
                _, df = run(f"btrfs filesystem df -b {mnt} | grep -E '^Data'", 15)
                report.info[tag + " data-df"] = df.strip()
    finally:
        run(f"rm -f {path}; sync", 120)


def bench_btrfs_raw(host: str, password: str, report: Report, serial: str) -> None:
    """Single-disk ceiling: same jobs on the raw disk by serial (destroys its
    content; guarded by btrfs_resolve; needs --i-accept-wipe)."""
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    tag = f"rawdisk {serial}"
    try:
        dev = btrfs_resolve(host, password, [serial])[0]
    except RuntimeError as e:
        report.add(tag, False, f"REFUSED: {e}")
        return
    for name, rw, bs, qd, write, rt in BTRFS_JOBS:
        if not write:
            run("sync; echo 3 > /proc/sys/vm/drop_caches", 60)
        _pool_job(
            run,
            tag,
            name,
            btrfs_fio_cmd(dev, rw, bs, qd, rt if rt is None else BTRFS_RUNTIME_S, 0),
            write,
            BTRFS_WRITE_LIMIT_S
            if rt is None
            else BTRFS_RUNTIME_S + POOL_FIO_SLACK_S + 60,
            bs,
            report,
        )


# ---- raw hash speed (AF_ALG), the btrfs checksum algorithms ----
_HASH_REMOTE_SCRIPT = """
import socket, os, time, json
ALGS = ["crc32c", "xxhash64", "sha256", "blake2b-256"]
def drivers(name):
    out = []
    for blk in open("/proc/crypto").read().split("\\n\\n"):
        d = dict(l.split(":", 1) for l in blk.splitlines() if ":" in l)
        d = {k.strip(): v.strip() for k, v in d.items()}
        if d.get("name") == name and d.get("type") in ("shash", "ahash"):
            out.append((d["driver"], int(d["priority"])))
    return sorted(out, key=lambda x: -x[1])
def run(sel, chunk, total):
    s = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET, 0)
    try:
        s.bind(("hash", sel))
    except OSError as e:
        return {"error": str(e)}
    op, _ = s.accept()
    buf = os.urandom(chunk)
    n = total // chunk
    t0 = time.monotonic()
    for _ in range(n):
        op.send(buf)
        op.recv(64)
    dt = time.monotonic() - t0
    return {"mbps": n * chunk / dt / 1e6}
def run_stream(sel, chunk, total):
    s = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET, 0)
    try:
        s.bind(("hash", sel))
    except OSError as e:
        return {"error": str(e)}
    op, _ = s.accept()
    buf = os.urandom(chunk)
    n = total // chunk
    t0 = time.monotonic()
    for _ in range(n - 1):
        op.send(buf, socket.MSG_MORE)
    op.send(buf)
    op.recv(64)
    dt = time.monotonic() - t0
    return {"mbps": n * chunk / dt / 1e6}
res = []
for a in ALGS:
    for drv, prio in drivers(a):
        r = {"alg": a, "driver": drv, "prio": prio}
        # AF_ALG binds by generic name only (driver names give ENOENT): top priority wins
        r["128k"] = run_stream(a, 128 << 10, 512 << 20)
        r["4k"] = run(a, 4096, 64 << 20)
        res.append(r)
        break
print(json.dumps(res))
"""


def bench_hash(host: str, password: str, report: Report) -> None:
    payload = base64.b64encode(_HASH_REMOTE_SCRIPT.encode()).decode()
    rc, out = run_remote(
        host,
        password,
        f"echo {payload} | base64 -d > /var/tmp/_bench_hash.py && python3 /var/tmp/_bench_hash.py; rm -f /var/tmp/_bench_hash.py",
        timeout=180,
    )
    try:
        rows = json.loads(out.strip().splitlines()[-1])
    except (json.JSONDecodeError, IndexError):
        report.add("hash", False, f"rc={rc} no JSON: {out.strip()[-300:]}")
        return
    for r in rows:
        for k in ("128k", "4k"):
            v = r[k]
            name = f"hash {r['alg']} [{r['driver']}] {k}"
            if "mbps" in v:
                report.add(
                    name,
                    True,
                    f"{v['mbps']:.0f} MB/s (prio {r['prio']})",
                    metric=v["mbps"],
                )
            else:
                report.add(name, True, f"n/a: AF_ALG bind refused ({v['error']})")


# no loop device in this kernel: RAM-backed block devices are zram (incompressible data
# is stored raw; the failed-compress attempt is a constant CPU cost across csums)
_ZRAM_ADD = (
    "for n in 0 1; do i=$(cat /sys/class/zram-control/hot_add); "
    "echo 1200M > /sys/block/zram$i/disksize; echo /dev/zram$i; done > /dev/shm/btram.devs"
)
_ZRAM_DEL = (
    "for d in $(cat /dev/shm/btram.devs); do "
    "echo ${d#/dev/zram} > /sys/class/zram-control/hot_remove; done; rm -f /dev/shm/btram.devs"
)


def bench_btrfs_ram(host: str, password: str, report: Report) -> None:
    """btrfs RAID1 on two zram devices, per csum: the in-kernel checksum
    cost with the disks out of the picture (AF_ALG exposes only sha256)."""
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    mnt = "/mnt/btrfs-ram"
    for csum in BTRFS_CSUMS:
        rc, out = run(
            f"set -e; umount {mnt} 2>/dev/null || true; mkdir -p {mnt}; {_ZRAM_ADD}; "
            f"mkfs.btrfs -q -f -d raid1 -m raid1 --csum {csum} $(cat /dev/shm/btram.devs); "
            f"mount -o noatime $(head -1 /dev/shm/btram.devs) {mnt}",
            60,
        )
        tag = f"btrfs-ram {csum}"
        if rc != 0:
            report.add(tag, False, f"setup failed rc={rc}: {out.strip()[-200:]}")
        else:
            for name, rw, write in (
                ("seq-write-1M", "write", True),
                ("seq-read-1M", "read", False),
            ):
                if not write:
                    run("sync; echo 3 > /proc/sys/vm/drop_caches", 60)
                _pool_job(
                    run,
                    tag,
                    name,
                    f"fio --name=r --filename={mnt}/f --size=900M --loops=4 --direct=1 --ioengine=libaio "
                    f"--rw={rw} --bs=1M --iodepth=8 --numjobs=1 --end_fsync=1 --refill_buffers "
                    "--randrepeat=0 --group_reporting --output-format=json",
                    write,
                    90,
                    "1M",
                    report,
                )
        run(
            f"umount {mnt}; {_ZRAM_DEL}",
            60,
        )


# ---- dm-crypt aes-xts per implementation, RAM-backed so the disk is out of it ----
CRYPT_IMPLS = (
    ("default", "capi:xts(aes)-plain64"),
    ("xts-aes-al-ssm", "capi:xts-aes-al-ssm-plain64"),
    ("xts-aes-ce", "capi:xts-aes-ce-plain64"),
    ("xts-aes-neon", "capi:xts-aes-neon-plain64"),
    ("xts-aes-lib", "capi:xts-aes-lib-plain64"),
    # 4 KiB dm-crypt sectors: one request per 4 KiB instead of per 512 B (#412)
    ("xts-aes-al-ssm 4k", "capi:xts-aes-al-ssm-plain64", " 1 sector_size:4096"),
    ("xts-aes-ce 4k", "capi:xts-aes-ce-plain64", " 1 sector_size:4096"),
)
CRYPT_STATE = "/dev/shm/bench-crypt.zram"
CRYPT_MIB = 1024
CRYPT_RUNTIME_S = 10


def _ssm_diag(run) -> dict[str, str]:
    """al_ssm devlink counters now ({} when the engine is absent)."""
    rc, show = run("devlink health show", 20)
    bdf = find_ssm_bdf(show) if rc == 0 else None
    if not bdf:
        return {}
    rc, out = run(f"devlink health diagnose pci/{bdf} reporter ssm", 20)
    return parse_ssm_diag(out) if rc == 0 else {}


def _ssm_split(before: dict[str, str], after: dict[str, str]) -> str:
    """Per-request cost split from two diagnose snapshots (#412): where a request's
    time went (ns/request) and how it was completed."""

    def d(k: str) -> int:
        try:
            return int(after[k]) - int(before[k])
        except (KeyError, ValueError):
            return 0

    n = d("submitted")
    if not n:
        return "al_ssm: no requests (engine unused)"
    db = d("doorbells")
    batch = f" batch {n / db:.1f}" if db else ""
    return (
        f"al_ssm {n} req: submit {d('submit_ns') // n} ns/req, spin {d('spin_ns') // n} ns/req, "
        f"lockwait {d('lock_wait_ns') // n} ns/req, "
        f"inline {d('inline_done')} async {d('async')} irqs {d('irqs')} "
        f"polls {d('poll_cycles')}{batch}"
    )


SSM_STATS = "/sys/module/al_ssm/parameters/stats"


def bench_crypt_impls(
    host: str, password: str, report: Report, stats: bool = False
) -> None:
    """stats: time the al_ssm submit/lock/spin sections (costs ~4% CPU, so off for headline runs)."""
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    if stats:
        run(f"echo 1 > {SSM_STATS}", 10)
    for name, spec, *opts in CRYPT_IMPLS:
        key = secrets.token_hex(64)
        extra = opts[0] if opts else ""
        ssm_before = _ssm_diag(run) if "al-ssm" in name else {}
        rc, out = run(
            f"set -e; i=$(cat /sys/class/zram-control/hot_add); echo $i > {CRYPT_STATE}; "
            f"echo {CRYPT_MIB}M > /sys/block/zram$i/disksize; "
            f'dmsetup create btbench --table "0 {CRYPT_MIB * 2048} crypt {spec} {key} 0 /dev/zram$i 0{extra}"; echo ok',
            60,
        )
        tag = f"crypt {name}"
        if rc != 0:
            report.add(
                tag, True, f"n/a: dm-crypt rejected {spec}: {out.strip()[-150:]}"
            )
        else:
            for rw, write in (("write", True), ("read", False)):
                _pool_job(
                    run,
                    tag,
                    f"seq-{rw}-1M",
                    f"fio --name=c --filename=/dev/mapper/btbench --direct=1 --ioengine=libaio "
                    f"--rw={rw} --bs=1M --iodepth=8 --size={CRYPT_MIB}M --runtime={CRYPT_RUNTIME_S} "
                    "--time_based --group_reporting --output-format=json",
                    write,
                    CRYPT_RUNTIME_S + POOL_FIO_SLACK_S,
                    "1M",
                    report,
                )
        run(
            "dmsetup remove btbench 2>&1; "
            f"echo $(cat {CRYPT_STATE}) > /sys/class/zram-control/hot_remove; rm -f {CRYPT_STATE}",
            60,
        )
        if ssm_before:
            report.info[tag] = _ssm_split(ssm_before, _ssm_diag(run))
    if stats:
        run(f"echo 0 > {SSM_STATS}", 10)


CRYPT_PERF_S = (
    2  # perf record wraps the whole fio run: 2 s is enough samples at 1M req/s
)
CRYPT_PERF_ARGS = (
    ("xts-aes-al-ssm", "capi:xts-aes-al-ssm-plain64", ""),
    ("xts-aes-al-ssm 4k", "capi:xts-aes-al-ssm-plain64", " 1 sector_size:4096"),
    ("xts-aes-ce", "capi:xts-aes-ce-plain64", ""),
)


def bench_crypt_perf(host: str, password: str, report: Report) -> None:
    """Where the CPU goes in dm-crypt on zram: perf record -a over a 2 s fio write,
    top symbols into the snapshot info (#412). Same dm-crypt setup as --crypt-impls."""
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    for name, spec, extra in CRYPT_PERF_ARGS:
        key = secrets.token_hex(64)
        rc, out = run(
            f"set -e; i=$(cat /sys/class/zram-control/hot_add); echo $i > {CRYPT_STATE}; "
            f"echo {CRYPT_MIB}M > /sys/block/zram$i/disksize; "
            f'dmsetup create btbench --table "0 {CRYPT_MIB * 2048} crypt {spec} {key} 0 /dev/zram$i 0{extra}"; echo ok',
            60,
        )
        tag = f"cryptperf {name}"
        if rc != 0:
            report.add(
                tag, True, f"n/a: dm-crypt rejected {spec}: {out.strip()[-150:]}"
            )
        else:
            rc, out = run(
                "cd /dev/shm && perf record -q -a -g -o bench-crypt.perf -- "
                "fio --name=c --filename=/dev/mapper/btbench --direct=1 --ioengine=libaio "
                f"--rw=write --bs=1M --iodepth=8 --size={CRYPT_MIB}M --runtime={CRYPT_PERF_S} "
                "--time_based --group_reporting >/dev/null 2>&1; "
                "perf report -q -i bench-crypt.perf --no-children --sort sym -g none "
                "--stdio 2>/dev/null | grep -v '^$' | head -14; rm -f bench-crypt.perf*",
                CRYPT_PERF_S + 60,
            )
            report.add(tag, rc == 0, "top symbols in snapshot info")
            report.info[tag] = " | ".join(
                " ".join(ln.split()) for ln in out.strip().splitlines()
            )
        run(
            "dmsetup remove btbench 2>&1; "
            f"echo $(cat {CRYPT_STATE}) > /sys/class/zram-control/hot_remove; rm -f {CRYPT_STATE}",
            60,
        )


def _run_local(cmd: list[str], timeout: int = 60) -> tuple[int, str]:
    try:
        r = subprocess.run(
            cmd, capture_output=True, text=True, timeout=timeout, check=False
        )
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return 124, f"{cmd[0]} timed out after {timeout}s"


def bench_pool_nfs(
    host: str,
    password: str,
    report: Report,
    pool: str,
    iface: str = "enp0s2",
    runtime: int = POOL_FIO_RUNTIME_S,
    size: str = POOL_FIO_SIZE,
) -> None:
    """NFS over the box's `iface` address, mounted on this host. Own dataset
    <pool>/bench/nfs, own share (deleted by id); other shares untouched."""
    tag = f"nfsfio {pool}"
    root = f"{pool}/bench"
    ds = f"{root}/nfs"
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    ip = _iface_ip(host, password, iface)
    if not ip:
        report.add(tag, False, f"no IPv4 on box {iface}")
        return
    rc, mac_box = run(f"cat /sys/class/net/{iface}/address", 10)
    _, route = _run_local(["ip", "-o", "route", "get", ip])
    m = re.search(r"dev (\S+)", route)
    nic = m.group(1) if m else "?"
    _run_local(["ping", "-c1", "-W1", ip], 5)
    _, neigh = _run_local(["ip", "neigh", "show", ip])
    if mac_box.strip().lower() not in neigh.lower():
        report.add(
            tag,
            False,
            f"ip neigh {ip} is not {iface} MAC {mac_box.strip()}: {neigh.strip()}",
        )
        return
    rc, out = run(f"zfs list -H -o name {root} 2>&1", 15)
    made_root = rc != 0
    if made_root:
        rc, out = run(f"zfs create -o compression=lz4 -o recordsize=1M {root}", 30)
    rc, out = run(f"zfs create -o recordsize=1M {ds}", 30)
    if rc != 0:
        report.add(tag, False, f"dataset create failed: {out.strip()[-200:]}")
        if made_root:
            run(f"zfs destroy -r {root}", 60)
        return
    share_id = None
    mnt = Path("tmp/nfs-bench").resolve()
    mounted = False
    started_nfs = False
    try:
        # A share without a running nfs service makes the client mount hang (2026-11-15).
        rc, out = run('midclt call service.query \'[["service","=","nfs"]]\'', 30)
        if '"RUNNING"' not in out:
            rc, out = run(
                "midclt call -j service.control START nfs '{\"silent\": false}'", 60
            )
            if rc != 0:
                report.add(
                    tag, False, f"nfs service start failed: {out.strip()[-200:]}"
                )
                return
            started_nfs = True
        spec = json.dumps(
            {
                "path": f"/mnt/{ds}",
                "networks": [f"{ip.rsplit('.', 1)[0]}.0/24"],
                # fio runs unprivileged on the host; the temp dataset is root-owned.
                "mapall_user": "root",
                "mapall_group": "root",
                "comment": "bench-all temporary",
            }
        )
        rc, out = run(f"midclt call sharing.nfs.create '{spec}'", 30)
        try:
            share_id = json.loads(out.strip().splitlines()[-1])["id"]
        except (ValueError, KeyError, IndexError, TypeError):
            report.add(tag, False, f"sharing.nfs.create failed: {out.strip()[-200:]}")
            return
        mnt.mkdir(parents=True, exist_ok=True)
        rc, out = _run_local(
            [
                "sudo",
                "-n",
                "mount",
                "-t",
                "nfs",
                "-o",
                "vers=4.2,rsize=1048576,wsize=1048576",
                f"{ip}:/mnt/{ds}",
                str(mnt),
            ],
            30,
        )
        if rc != 0:
            report.add(tag, False, f"mount failed: {out.strip()[-200:]}")
            return
        mounted = True
        _, opts = _run_local(["findmnt", "-no", "OPTIONS", str(mnt)])
        report.info[tag] = (
            f"{ip} ({iface} {mac_box.strip()}) via host {nic}; {opts.strip()}"
        )
        lrun = lambda s, t: _run_local(["bash", "-c", s], t)  # noqa: E731
        path = f"{mnt}/f"
        rc, out = lrun(
            pool_fio_cmd(path, "write", "1M", 16, None, size), NFS_FIO_LAYOUT_LIMIT_S
        )
        if rc != 0:
            report.add(f"{tag} layout", False, f"rc={rc} {out.strip()[-200:]}")
            return
        for label, rw, bs, qd, write in NFS_FIO_JOBS:
            _pool_job(
                lrun,
                tag,
                label,
                pool_fio_cmd(path, rw, bs, qd, runtime, size),
                write,
                runtime + POOL_FIO_SLACK_S,
                bs,
                report,
            )
    finally:
        if mounted:
            _run_local(["sudo", "-n", "umount", str(mnt)], 30)
        if share_id is not None:
            run(f"midclt call sharing.nfs.delete {share_id}", 30)
        if started_nfs:
            run("midclt call -j service.control STOP nfs '{\"silent\": false}'", 60)
        rc, out = run(f"zfs destroy -r {ds}", 120)
        if made_root:
            run(f"zfs destroy -r {root}", 120)
        report.add(
            f"{tag} cleanup",
            rc == 0,
            f"share {share_id} deleted, {ds} destroyed: rc={rc}",
        )


# ======== Fedora shares: network ceiling, SMB/NFS, btrfs read spreading (#372) ========
# Opt-in, never --idle. Disks are addressed by serial; only files named awto-bench* are written.
SHARES_MNT = Path("tmp/shares-bench")
SHARES_BOX_IFACE = "enp0s2"
SHARES_SMB_SECTION = "woomera-fedora-smb"
SHARES_TARGETS = {"mirror": "/srv/mirror", "single": "/srv/single", "system": "/"}
SHARES_SEQ_SIZE = "4G"  # >= box RAM (3.8 GB); box cache dropped before every read pass
SHARES_RAND_RUNTIME_S = 20
SHARES_SMALL_FILES = 5000
SHARES_SEQ_LIMIT_S = (
    250  # 4 GiB at a 20 MB/s floor = 205 s, x1.25; expiry = job FAIL with this limit
)
SHARES_FS_STOP_C = 63  # Dan: stop and report at >= 63 C drive temperature
IPERF_PORT = 5710
IPERF_SECS = (
    10  # past TCP ramp-up (~1 s); expiry of the client = 25 s (+15 s connect slack)
)
READSPREAD_SERIALS = ("VGG8B0LG", "VGG8ASZG")
READSPREAD_RUNTIME_S = 20
READSPREAD_REPEATS = 3
READSPREAD_COUNTS = (1, 2, 4)
READSPREAD_FILE = "4G"


def box_drive_temps(host: str, password: str) -> dict[str, int]:
    """Hottest of SMART 194/190 per sd? disk (raw value column)."""
    rc, out = run_remote(
        host,
        password,
        "for d in /dev/sd?; do echo \"@@$d\"; smartctl -A $d | grep -E '^(190|194) '; done",
        timeout=40,
    )
    temps: dict[str, int] = {}
    cur = None
    for ln in out.splitlines():
        if ln.startswith("@@"):
            cur = ln[2:]
        elif cur and len(ln.split()) >= 10 and ln.split()[9].isdigit():
            temps[cur] = max(temps.get(cur, 0), int(ln.split()[9]))
    return temps


def temp_ok(host: str, password: str, report: Report, tag: str) -> bool:
    temps = box_drive_temps(host, password)
    hot = {d: t for d, t in temps.items() if t >= SHARES_FS_STOP_C}
    if hot:
        report.add(
            f"{tag} temp-guard", False, f"STOP: drive >= {SHARES_FS_STOP_C} C {hot}"
        )
        return False
    report.info[f"{tag} temps"] = str(temps)
    return True


def _stat_busy(a: str, b: str) -> float | None:
    """Whole-system busy % between two /proc/stat `cpu ...` lines."""
    try:
        x = [int(v) for v in a.split()[1:]]
        y = [int(v) for v in b.split()[1:]]
    except ValueError:
        return None
    d = [q - p for p, q in zip(x, y)]
    tot = sum(d[:8])
    return None if tot <= 0 else 100.0 * (tot - d[3] - d[4]) / tot


def _local_stat() -> str:
    return Path("/proc/stat").read_text().splitlines()[0]


def _box_stat(host: str, password: str) -> str:
    return run_remote(host, password, "head -1 /proc/stat", timeout=15)[1].strip()


def _drop_all(host: str, password: str) -> None:
    """Page cache gone on both ends before a read pass (box 3.8 GB, workstation 62 GB)."""
    _run_local(
        ["sudo", "-n", "sh", "-c", "sync; echo 3 > /proc/sys/vm/drop_caches"], 60
    )
    run_remote(host, password, "sync; echo 3 > /proc/sys/vm/drop_caches", timeout=60)


def bench_net_ceiling(host: str, password: str, report: Report) -> dict | None:
    """iperf3 box<->this host on the box's 10G address, both directions, 1 and 4 streams.
    Records which workstation NIC, the MAC in `ip neigh`, link speed and NIC counter deltas."""
    tag = "net-ceiling"
    ip = _iface_ip(host, password, SHARES_BOX_IFACE)
    if not ip:
        report.add(tag, False, f"no IPv4 on box {SHARES_BOX_IFACE}")
        return None
    _, mac_box = run_remote(
        host, password, f"cat /sys/class/net/{SHARES_BOX_IFACE}/address", 10
    )
    _run_local(["ping", "-c1", "-W1", ip], 5)
    _, route = _run_local(["ip", "-o", "route", "get", ip])
    m = re.search(r"dev (\S+)", route)
    nic = m.group(1) if m else ""
    _, neigh = _run_local(["ip", "neigh", "show", ip])
    if not nic or mac_box.strip().lower() not in neigh.lower():
        report.add(
            tag,
            False,
            f"ip neigh {ip} is not {SHARES_BOX_IFACE} {mac_box.strip()}: {neigh.strip()}",
        )
        return None
    try:
        speed = int(Path(f"/sys/class/net/{nic}/speed").read_text())
    except (OSError, ValueError):
        speed = 0
    _, box_speed = run_remote(
        host, password, f"cat /sys/class/net/{SHARES_BOX_IFACE}/speed", 10
    )

    def counters() -> tuple[int, int, int, int]:
        lrx = int(Path(f"/sys/class/net/{nic}/statistics/rx_bytes").read_text())
        ltx = int(Path(f"/sys/class/net/{nic}/statistics/tx_bytes").read_text())
        _, o = run_remote(
            host,
            password,
            f"cat /sys/class/net/{SHARES_BOX_IFACE}/statistics/rx_bytes /sys/class/net/{SHARES_BOX_IFACE}/statistics/tx_bytes",
            15,
        )
        v = [int(x) for x in o.split()[:2]]
        return lrx, ltx, v[0], v[1]

    report.info[tag] = (
        f"box {SHARES_BOX_IFACE} {ip} {mac_box.strip()} {box_speed.strip()} Mb/s <-> host {nic} "
        f"{speed} Mb/s, neigh: {neigh.strip()}"
    )
    run_remote(
        host,
        password,
        f"pkill -f '^iperf3 -s -p {IPERF_PORT}' 2>/dev/null; iperf3 -s -p {IPERF_PORT} -D; true",
        15,
    )
    out: dict = {"nic": nic, "ip": ip}
    c0 = counters()
    try:
        for streams in (1, 4):
            for rev in (False, True):
                name = f"{tag} {streams}x {'box->host' if rev else 'host->box'}"
                cmd = [
                    "iperf3", "-c", ip, "-p", str(IPERF_PORT), "-t", str(IPERF_SECS),
                    "-P", str(streams), "--bind-dev", nic, "-J",
                ] + (["-R"] if rev else [])  # fmt: skip
                rc, txt = _run_local(cmd, IPERF_SECS + 15)
                try:
                    j = json.loads(txt[txt.find("{") :])
                    mbps = j["end"]["sum_received"]["bits_per_second"] / 1e6
                    cpu = j["end"]["cpu_utilization_percent"]
                except (ValueError, KeyError):
                    report.add(name, False, f"iperf3 rc={rc}: {txt.strip()[-160:]}")
                    continue
                report.add(
                    name,
                    True,
                    f"{mbps:.0f} Mb/s ({mbps / 8:.0f} MB/s) cpu host {cpu['host_total']:.0f}% box {cpu['remote_total']:.0f}%",
                    metric=mbps / 8,
                )
                out[f"{streams}x{'r' if rev else 'f'}"] = mbps / 8
    finally:
        run_remote(
            host,
            password,
            f"pkill -f '^iperf3 -s -p {IPERF_PORT}' 2>/dev/null; true",
            15,
        )
    c1 = counters()
    report.info[tag + " nic-bytes"] = (
        f"host {nic} rx +{(c1[0] - c0[0]) / 1e9:.1f} GB tx +{(c1[1] - c0[1]) / 1e9:.1f} GB; "
        f"box {SHARES_BOX_IFACE} rx +{(c1[2] - c0[2]) / 1e9:.1f} GB tx +{(c1[3] - c0[3]) / 1e9:.1f} GB"
    )
    return out


def _share_fio(
    path: str, rw: str, bs: str, qd: int, size: str, runtime: int | None
) -> str:
    parts = [
        "fio --name=awto-bench-share",
        f"--filename={path} --size={size}",
        "--direct=1 --ioengine=libaio --group_reporting",
        f"--rw={rw} --bs={bs} --iodepth={qd}",
        "--refill_buffers --buffer_compress_percentage=0 --randrepeat=0",
        "--output-format=json",
    ]
    if rw in ("write", "randwrite"):
        parts.append("--end_fsync=1")
    if runtime is not None:
        parts.append(f"--runtime={runtime} --time_based")
    return " ".join(parts)


def _share_job(
    host: str,
    password: str,
    report: Report,
    tag: str,
    name: str,
    cmd: str,
    write: bool,
    bs: str,
    limit: int,
) -> None:
    b0, l0 = _box_stat(host, password), _local_stat()
    rc, out = _run_local(["bash", "-c", cmd], limit)
    b1, l1 = _box_stat(host, password), _local_stat()
    r = parse_fio_json(out, write)
    if rc != 0 or r is None:
        report.add(
            f"{tag} {name}",
            False,
            f"fio rc={rc} (limit {limit}s): {out.strip()[-160:]}",
        )
        return
    bc, lc = _stat_busy(b0, b1), _stat_busy(l0, l1)
    report.add(
        f"{tag} {name}",
        True,
        f"{r['mbps']:.1f} MB/s {r['iops']:.0f} iops clat {r['clat_us']:.0f} us cpu box "
        f"{bc if bc is None else round(bc)}% host {lc if lc is None else round(lc)}%",
        metric=r["mbps"] if bs == "1M" else r["iops"],
    )


def _small_files(host: str, password: str, report: Report, tag: str, d: Path) -> None:
    d.mkdir(exist_ok=True)
    blob = os.urandom(4096)
    names = [d / f"f{i:05d}" for i in range(SHARES_SMALL_FILES)]
    b0, l0 = _box_stat(host, password), _local_stat()
    t0 = time.monotonic()
    for p in names:
        with open(p, "wb") as fh:
            fh.write(blob)
    tc = time.monotonic() - t0
    b1, l1 = _box_stat(host, password), _local_stat()
    report.add(
        f"{tag} small-create-4k",
        True,
        f"{SHARES_SMALL_FILES / tc:.0f} files/s ({tc:.1f} s) cpu box {_stat_busy(b0, b1) or 0:.0f}% host {_stat_busy(l0, l1) or 0:.0f}%",
        metric=SHARES_SMALL_FILES / tc,
    )
    _drop_all(host, password)
    b0, l0 = _box_stat(host, password), _local_stat()
    t0 = time.monotonic()
    for p in names:
        with open(p, "rb") as fh:
            fh.read()
    tr = time.monotonic() - t0
    b1, l1 = _box_stat(host, password), _local_stat()
    report.add(
        f"{tag} small-read-4k",
        True,
        f"{SHARES_SMALL_FILES / tr:.0f} files/s ({tr:.1f} s) cpu box {_stat_busy(b0, b1) or 0:.0f}% host {_stat_busy(l0, l1) or 0:.0f}%",
        metric=SHARES_SMALL_FILES / tr,
    )
    for p in names:
        p.unlink(missing_ok=True)
    d.rmdir()


def _mount_share(proto: str, ip: str, target: str, mnt: Path) -> tuple[bool, str]:
    mnt.mkdir(parents=True, exist_ok=True)
    if proto == "nfs":
        opts = "vers=4.2,rsize=1048576,wsize=1048576"
        rc, out = _run_local(
            [
                "sudo",
                "-n",
                "mount",
                "-t",
                "nfs4",
                "-o",
                opts,
                f"{ip}:{SHARES_TARGETS[target]}",
                str(mnt),
            ],
            30,
        )
        return rc == 0, out
    import yaml

    sec = (
        yaml.safe_load(
            Path(os.path.expanduser("~/.config/awto/secrets.yaml")).read_text()
        )
        or {}
    ).get(SHARES_SMB_SECTION) or {}
    if not sec.get("password"):
        return False, f"no secrets section {SHARES_SMB_SECTION}"
    cred = Path("tmp/smb-bench-cred")
    cred.write_text(f"username={sec['username']}\npassword={sec['password']}\n")
    cred.chmod(0o600)
    try:
        opts = f"credentials={cred.resolve()},vers=3.1.1,uid={os.getuid()},gid={os.getgid()},file_mode=0664,dir_mode=0775"
        rc, out = _run_local(
            [
                "sudo",
                "-n",
                "mount",
                "-t",
                "cifs",
                f"//{ip}/{target}",
                str(mnt),
                "-o",
                opts,
            ],
            30,
        )
    finally:
        cred.unlink(missing_ok=True)
    return rc == 0, out


def bench_shares(
    host: str,
    password: str,
    report: Report,
    proto: str,
    targets: list[str],
    size: str = SHARES_SEQ_SIZE,
) -> None:
    """fio + small-file test from this host onto a mounted box share (nfs4.2 or cifs 3.1.1)."""
    tag0 = f"share-{proto}"
    ip = _iface_ip(host, password, SHARES_BOX_IFACE)
    if not ip:
        report.add(tag0, False, f"no IPv4 on box {SHARES_BOX_IFACE}")
        return
    if proto == "nfs":
        rc, _ = run_remote(host, password, "grep -qw nfsd /proc/filesystems", 15)
        if rc != 0:
            report.add(
                tag0,
                True,
                "SKIP: box kernel has no NFSD (CONFIG_NFSD unset in the Fedora config)",
            )
            return
    _run_local(["ping", "-c1", "-W1", ip], 5)
    for target in targets:
        if proto == "smb" and target == "system":
            continue  # data drives only over SMB
        tag = f"{tag0} {target}"
        if not temp_ok(host, password, report, tag):
            return
        mnt = SHARES_MNT / f"{proto}-{target}"
        ok, msg = _mount_share(proto, ip, target, mnt)
        if not ok:
            report.add(tag, False, f"mount failed: {msg.strip()[-200:]}")
            continue
        try:
            _, opts = _run_local(["findmnt", "-no", "OPTIONS", str(mnt)])
            report.info[tag] = f"{ip} {opts.strip()}"
            base = mnt if target == "system" else mnt
            wd = base / "var/tmp" if target == "system" else base
            fpath = str(wd / "awto-bench-share.dat")
            jobs = (
                ("seq-write-1M", "write", "1M", 4, True, None, SHARES_SEQ_LIMIT_S),
                ("seq-read-1M", "read", "1M", 4, False, None, SHARES_SEQ_LIMIT_S),
                ("randread-4k", "randread", "4k", 16, False, SHARES_RAND_RUNTIME_S, SHARES_RAND_RUNTIME_S + 30),
                ("randwrite-4k", "randwrite", "4k", 16, True, SHARES_RAND_RUNTIME_S, SHARES_RAND_RUNTIME_S + 60),
            )  # fmt: skip
            for name, rw, bs, qd, write, rt, limit in jobs:
                if not write:
                    _drop_all(host, password)
                _share_job(
                    host,
                    password,
                    report,
                    tag,
                    name,
                    _share_fio(fpath, rw, bs, qd, size, rt),
                    write,
                    bs,
                    limit,
                )
            Path(fpath).unlink(missing_ok=True)
            if not temp_ok(host, password, report, tag + " pre-small"):
                return
            _small_files(host, password, report, tag, wd / "awto-bench-small")
        finally:
            _run_local(["sudo", "-n", "umount", str(mnt)], 30)


def bench_btrfs_readspread(
    host: str, password: str, report: Report, mnt: str = BTRFS_MNT
) -> None:
    """1/2/4 parallel direct 1M sequential readers (separate files, each READSPREAD_FILE) on the
    btrfs RAID1; aggregate MB/s + per-disk MB/s from /proc/diskstats (sectors read / fio runtime)."""
    tag = "readspread"
    run = lambda s, t: run_remote(host, password, s, timeout=t)  # noqa: E731
    label, detail = _btrfs_fs_label(host, password, mnt)
    if label is None:
        report.add(tag, True, f"SKIP: no btrfs mounted at {mnt} ({detail})")
        return
    rc, pol = run(f"cat /sys/fs/btrfs/$(findmnt -n -o UUID {mnt})/read_policy", 15)
    report.info[tag] = f"{detail}; read_policy {pol.strip()}"
    names = " ".join(
        f"$(basename $(readlink -f /dev/disk/by-id/ata-*_{s}))"
        for s in READSPREAD_SERIALS
    )
    nmax = max(READSPREAD_COUNTS)
    lay = " ".join(
        f"--name=awto-bench-l{i} --filename={mnt}/awto-bench-rs{i}.dat"
        for i in range(nmax)
    )
    rc, out = run(
        f"fio --size={READSPREAD_FILE} --direct=1 --ioengine=libaio --rw=write --bs=1M --iodepth=4 "
        f"--end_fsync=1 --refill_buffers --buffer_compress_percentage=0 --output-format=normal {lay} | tail -3",
        BTRFS_WRITE_LIMIT_S,
    )
    if rc != 0:
        report.add(f"{tag} layout", False, f"rc={rc} {out.strip()[-200:]}")
        return
    try:
        for n in READSPREAD_COUNTS:
            for rep in range(READSPREAD_REPEATS):
                name = f"{tag} n={n} run{rep + 1}"
                if not temp_ok(host, password, report, name):
                    return
                jobs = " ".join(
                    f"--name=awto-bench-r{i} --filename={mnt}/awto-bench-rs{i}.dat"
                    for i in range(n)
                )
                script = f"""sync; echo 3 > /proc/sys/vm/drop_caches
ds() {{ for d in {names}; do echo "@@$1 $d $(awk -v d=$d '$3==d {{print $6}}' /proc/diskstats)"; done; }}
ds a; echo "@@c0 $(head -1 /proc/stat)"
fio --size={READSPREAD_FILE} --direct=1 --ioengine=libaio --rw=read --bs=1M --iodepth=4 --group_reporting \
 --runtime={READSPREAD_RUNTIME_S} --time_based --output-format=json {jobs}
echo; echo "@@c1 $(head -1 /proc/stat)"; ds b"""
                rc, out = run(script, READSPREAD_RUNTIME_S + 60)
                try:
                    j = json.JSONDecoder().raw_decode(out[out.find("{") :])[0]["jobs"][
                        0
                    ]["read"]
                except (ValueError, KeyError, IndexError):
                    report.add(name, False, f"fio rc={rc}: {out.strip()[-160:]}")
                    continue
                secs = j["runtime"] / 1000.0
                sec = {"a": {}, "b": {}}
                for m in re.finditer(r"^@@([ab]) (\S+) (\d+)", out, re.M):
                    sec[m.group(1)][m.group(2)] = int(m.group(3))
                per = {
                    d: (sec["b"][d] - sec["a"][d]) * 512 / 1e6 / secs
                    for d in sec["a"]
                    if d in sec["b"]
                }
                c0 = re.search(r"^@@c0 (cpu .*)$", out, re.M)
                c1 = re.search(r"^@@c1 (cpu .*)$", out, re.M)
                cpu = _stat_busy(c0.group(1), c1.group(1)) if c0 and c1 else None
                disks = " ".join(f"{d}={v:.0f}" for d, v in per.items())
                report.add(
                    name,
                    True,
                    f"{j['bw_bytes'] / 1e6:.1f} MB/s aggregate; per-disk MB/s {disks}; cpu {cpu if cpu is None else round(cpu)}%",
                    metric=j["bw_bytes"] / 1e6,
                )
    finally:
        run(f"rm -f {mnt}/awto-bench-rs*.dat; sync", 120)


# ======== Health (link, MAC counters, kernel log) ========

HEALTH_IFACES = ("enp0s1", "enp0s2")
HEALTH_MODULES = ("al_eth_1g", "al_eth_10g")  # only the loaded ones are judged
# Kernel-log lines that mean a driver or the engine is in trouble. Narrower
# than soak-test.py's list on purpose: an unattended run must not cry wolf.
DMESG_BAD = re.compile(
    r"WARNING:|BUG:|\bOops\b|Call trace|Unable to handle|SError|hung task|soft lockup"
    r"|hard LOCKUP|rcu_sched|I/O error|ata\d+\.\d+: failed|reset failed|tx timeout"
    r"|Tx timeout|link is down|uncorrect|never completed|queue reset failed"
    r"|Failed to init DMA queue|completion error|DMA-API"
    r"|al_eth.*(error|fail|timeout|hang)",
    re.IGNORECASE,
)
# Known-benign and already tracked: #55 (MSI-X fallback works).
DMESG_BENIGN = (
    "of_irq_parse_pci: failed with rc=-22",
    "DMA-API: preallocated",  # DMA_API_DEBUG boot banners, not reports
    "DMA-API: debugging enabled",
)
# Error counters: any growth between two looks is a finding.
HEALTH_ERROR_COUNTERS = ("rx_errors", "rx_crc_errors", "tx_errors")
# Driver-private per-queue counters from `ethtool -S` (summed over queues): a
# short RX refill and a ring the watchdog kicked (#305), and every packet the
# driver itself discarded (#296). Each should stay 0 on a healthy box.
HEALTH_QUEUE_COUNTERS = (
    "rx_refill_fail",
    "rx_empty_ring",
    "rx_dropped",
    "tx_dropped",
    "tx_pad_err",
    "tx_dma_mapping_err",
    "tx_csum_err",
    "tx_frag_err",
)


class HealthState:
    """What the health subtest carries from one cycle to the next (--idle)."""

    def __init__(self) -> None:
        self.mark: str | None = None  # dmesg marker: only look at lines after it
        self.stats: dict[str, dict[str, int]] | None = None
        self.queue_stats: dict[str, dict[str, int]] | None = None
        # --idle: the first look records the counters instead of judging them,
        # so history from before the run is not a finding.
        self.baseline_first_look = False


def _health_script(mark: str | None) -> str:
    ifs = " ".join(HEALTH_IFACES)
    scan = f"sed -n '/{mark}/,$p'" if mark else "cat"
    return f"""echo '@@kernel'; uname -r
echo '@@vermagic'; for m in {" ".join(HEALTH_MODULES)}; do [ -d /sys/module/$m ] || continue; f=$(modinfo -n $m 2>/dev/null); [ -n "$f" ] || f=$(ls /lib/modules/$(uname -r)/*/$m.ko* /lib/modules/$(uname -r)/*/*/$m.ko* 2>/dev/null | head -n1); echo "$m $([ -n "$f" ] && modinfo -F vermagic "$f" 2>/dev/null || echo '?')"; done
echo '@@link'; for i in {ifs}; do echo "$i speed=$(cat /sys/class/net/$i/speed 2>/dev/null) carrier=$(cat /sys/class/net/$i/carrier 2>/dev/null) oper=$(cat /sys/class/net/$i/operstate 2>/dev/null)"; done
echo '@@stats'; for i in {ifs}; do echo "$i $(for c in {" ".join(HEALTH_ERROR_COUNTERS)}; do echo -n "$c=$(cat /sys/class/net/$i/statistics/$c 2>/dev/null) "; done)"; done
echo '@@coalesce'; for i in {ifs}; do echo "$i $(ethtool -c $i 2>&1 | grep -i 'Adaptive RX')"; done
echo '@@qstats'; for i in {ifs}; do echo "$i $(ethtool -S $i 2>&1 | grep -E '_({"|".join(HEALTH_QUEUE_COUNTERS)}):' | tr -d ' ' | tr '\\n' ' ')"; done
echo '@@dmesg'; dmesg | {scan}
"""


def parse_sections(text: str) -> dict[str, str]:
    """Split output on '@@name' marker lines."""
    out: dict[str, list[str]] = {}
    cur = None
    for line in text.splitlines():
        if line.startswith("@@"):
            cur = line[2:].strip()
            out[cur] = []
        elif cur is not None:
            out[cur].append(line)
    return {k: "\n".join(v).strip() for k, v in out.items()}


def parse_link(text: str) -> dict[str, dict[str, str]]:
    links = {}
    for m in re.finditer(r"^(\S+) speed=(\S*) carrier=(\S*) oper=(\S*)", text, re.M):
        links[m[1]] = {"speed": m[2], "carrier": m[3], "oper": m[4]}
    return links


def parse_adaptive_rx(text: str) -> dict[str, str]:
    """'<iface> Adaptive RX: off  TX: n/a' lines -> {iface: 'on'|'off'|...}.
    Off is the vendor default on Alpine (#304); on reprograms the IOFIC
    interval from rx_poll on every completion."""
    out = {}
    for m in re.finditer(r"^(\S+) Adaptive RX:\s*(\S+)", text, re.M):
        out[m[1]] = m[2]
    return out


def parse_counters(text: str) -> dict[str, dict[str, int]]:
    stats: dict[str, dict[str, int]] = {}
    for line in text.splitlines():
        parts = line.split()
        if not parts:
            continue
        stats[parts[0]] = {
            k: int(v)
            for k, v in (p.split("=", 1) for p in parts[1:] if "=" in p)
            if v.isdigit()
        }
    return stats


def parse_queue_stats(text: str) -> dict[str, dict[str, int]]:
    """'<iface> queue_0_rx_refill_fail:0 queue_1_rx_refill_fail:0 ...' lines ->
    {iface: {rx_refill_fail: <sum over queues>, ...}}; an interface with none of
    the counters is left out."""
    out: dict[str, dict[str, int]] = {}
    for line in text.splitlines():
        parts = line.split()
        if not parts:
            continue
        sums = dict.fromkeys(HEALTH_QUEUE_COUNTERS, 0)
        seen = False
        for p in parts[1:]:
            m = re.fullmatch(r"queue_\d+_(\w+):(\d+)", p)
            if m and m[1] in sums:
                sums[m[1]] += int(m[2])
                seen = True
        if seen:  # a driver without the counters is "no data", not "zero"
            out[parts[0]] = sums
    return out


def counter_growth(
    prev: dict[str, dict[str, int]] | None,
    cur: dict[str, dict[str, int]],
    names: tuple[str, ...] = HEALTH_ERROR_COUNTERS,
) -> list[str]:
    """Error counters that grew since the previous look; with no previous look
    (one-shot run) any nonzero counter counts, as test-eth.py judged it."""
    grown = []
    for iface, ctrs in sorted(cur.items()):
        for name in names:
            if name not in ctrs:
                continue
            before = (prev or {}).get(iface, {}).get(name, 0)
            if ctrs[name] > before:
                grown.append(f"{iface} {name} {before}->{ctrs[name]}")
    return grown


def dmesg_trouble(text: str) -> list[str]:
    return [
        line.strip()
        for line in text.splitlines()
        if DMESG_BAD.search(line) and not any(b in line for b in DMESG_BENIGN)
    ]


def judge_health(
    sections: dict[str, str], state: HealthState
) -> tuple[list[tuple[str, bool, str]], dict[str, float]]:
    """(checks, metrics) from one health look. Pure: no I/O."""
    checks: list[tuple[str, bool, str]] = []
    metrics: dict[str, float] = {}
    kernel = sections.get("kernel", "")
    mods = {}  # "<module> <vermagic> ..." per loaded module; "?" = no .ko found
    for line in sections.get("vermagic", "").splitlines():
        parts = line.split()
        if parts:
            mods[parts[0]] = parts[1] if len(parts) > 1 else "?"
    stale = sorted(m for m, v in mods.items() if v != kernel)
    checks.append(
        (
            "health al_eth module",
            bool(kernel) and bool(mods) and not stale,
            "no al_eth module loaded"
            if not mods
            else f"{', '.join(f'{m} vermagic={v}' for m, v in sorted(mods.items()))}"
            f" running={kernel or '?'}",
        )
    )
    links = parse_link(sections.get("link", ""))
    for iface in HEALTH_IFACES:
        link = links.get(iface)
        if not link:
            checks.append((f"health link {iface}", False, "no data"))
            continue
        up = link["carrier"] == "1" and link["oper"] == "up"
        checks.append(
            (
                f"health link {iface}",
                up,
                f"speed={link['speed']} carrier={link['carrier']} oper={link['oper']}",
            )
        )
        if link["speed"].isdigit():
            metrics[f"link {iface} speed Mbps"] = float(link["speed"])
    adaptive = parse_adaptive_rx(sections.get("coalesce", ""))
    on = sorted(i for i, v in adaptive.items() if v != "off")
    checks.append(
        (
            "health adaptive moderation off",
            not on and set(adaptive) >= set(HEALTH_IFACES),
            f"on/unknown: {', '.join(on)}"
            if on
            else (
                "off on " + ", ".join(sorted(adaptive))
                if adaptive
                else "no coalesce data"
            ),
        )
    )
    cur = parse_counters(sections.get("stats", ""))
    if state.stats is None and state.baseline_first_look:
        state.stats = cur
    grown = counter_growth(state.stats, cur)
    checks.append(
        (
            "health MAC counters",
            not grown and bool(cur),
            ", ".join(grown) or ("no growth" if state.stats else "all zero")
            if cur
            else "no counters",
        )
    )
    state.stats = cur
    qcur = parse_queue_stats(sections.get("qstats", ""))
    if state.queue_stats is None and state.baseline_first_look:
        state.queue_stats = qcur
    qgrown = counter_growth(state.queue_stats, qcur, HEALTH_QUEUE_COUNTERS)
    checks.append(
        (
            "health queue drop counters",
            not qgrown and set(qcur) >= set(HEALTH_IFACES),
            ", ".join(qgrown) or ("no growth" if qcur else "no queue counters"),
        )
    )
    state.queue_stats = qcur
    bad = dmesg_trouble(sections.get("dmesg", ""))
    checks.append(
        (
            "health kernel log",
            not bad,
            f"{len(bad)} line(s): {bad[0]}" if bad else "no trouble lines",
        )
    )
    return checks, metrics


def bench_health(
    host: str, password: str, report: Report, state: HealthState | None = None
) -> None:
    state = state or HealthState()
    # Waits for: one ssh round trip plus dmesg. Limit = connect + slack.
    rc, out = run_remote(
        host,
        password,
        _health_script(state.mark),
        timeout=DMA_SSH_CONNECT_S + DMA_SLACK_S,
    )
    if rc != 0:
        report.add("health", False, f"rc={rc}: {out.strip()[-200:]}")
        return
    sections = parse_sections(out)
    report.info["kernel"] = sections.get("kernel", "")
    checks, metrics = judge_health(sections, state)
    for name, ok, detail in checks:
        report.add(name, ok, detail)
    report.metrics.update(metrics)


def mark_dmesg(host: str, password: str, state: HealthState, stamp: str) -> None:
    """Put a marker in the kernel log; the next health look reads from it."""
    mark = f"bench-all mark {stamp}"
    rc, _ = run_remote(
        host,
        password,
        f"echo '{mark}' > /dev/kmsg",
        timeout=DMA_SSH_CONNECT_S + DMA_SLACK_S,
    )
    if rc == 0:
        state.mark = mark


# ======== DMA engine (al_dma, via dmatest) ========

DMA_CHAN = "dma0chan0"
DMATEST_SYSFS = "/sys/module/dmatest/parameters"
# dmatest per-op completion timeout (ms). Waits for: one op's completion
# callback. Expected ~1 ms/op (#23); the driver aborts a stalled op at
# AL_DMA_STALL_MS = 50 (#288), so the abort lands first: 100 ms = 2x that.
# On expiry dmatest counts 'test timed out' and the check fails.
DMATEST_OP_TIMEOUT_MS = 100
# Slowest rate any dmatest thread has measured: pq 1998 iops, xor 2130 iops
# before the #286 fix (#23, 2026-08-29); xor 12743 / copy 13716 after.
DMA_MIN_IOPS = 2000
# dmatest sleeps 100 ms after every 'prep error' (dmatest.c, `if (!tx)`), so
# runs that expect refusals use few iterations: 300 x ~0.9 x 0.1 s ~= 27 s.
DMATEST_PREP_ERROR_SLEEP_S = 0.1
DMA_REFUSAL_ITERATIONS = 300
DMA_SSH_CONNECT_S = 8  # ConnectTimeout in _box.sshpass_argv
DMA_SLACK_S = 5  # dmatest thread start + dmesg grep over ssh
# Stopping a finished run is kthread_stop on idle threads (~ms). 15 s = far
# above that; expiry means a thread is stuck in the engine: skip, reboot.
DMA_STOP_TIMEOUT_S = 15

_DMATEST_SUMMARY = re.compile(
    r"dmatest: (?P<thr>\S+): summary (?P<tests>\d+) tests, (?P<fail>\d+) failures "
    r"(?P<iops>[\d.]+) iops (?P<kbs>\d+) KB/s"
)
_DMATEST_RESULT = re.compile(r"dmatest: (?P<thr>\S+): result #\d+: '(?P<what>[^']+)'")
_DMA_BAD_KERNEL = re.compile(
    r"Failed to init DMA queue|BUG:|Oops|WARNING:|never completed|queue reset failed"
    r"|completion error|rejected"
)


def dma_run_limit_s(iterations: int, refused_fraction: float = 0.0) -> int:
    """Wait limit for one blocking dmatest run: slowest expected thread
    (DMA_MIN_IOPS) plus dmatest's sleep per refused op, x 1.25, plus ssh
    connect and slack. Expiry: engine presumed wedged, the phase FAILs."""
    work = (
        iterations / DMA_MIN_IOPS
        + iterations * refused_fraction * DMATEST_PREP_ERROR_SLEEP_S
    )
    return int(work * 1.25) + DMA_SSH_CONNECT_S + DMA_SLACK_S


def parse_dmatest(text: str) -> dict:
    """Per-thread summaries, failure kinds, and kernel-log trouble."""
    summaries = {
        m["thr"]: {
            "tests": int(m["tests"]),
            "failures": int(m["fail"]),
            "iops": float(m["iops"]),
        }
        for m in _DMATEST_SUMMARY.finditer(text)
    }
    kinds: dict[str, dict[str, int]] = {}
    for m in _DMATEST_RESULT.finditer(text):
        k = kinds.setdefault(m["thr"], {})
        k[m["what"]] = k.get(m["what"], 0) + 1
    return {
        "summaries": summaries,
        "failure_kinds": kinds,
        "kernel_trouble": _DMA_BAD_KERNEL.findall(text),
    }


def judge_dmatest(parsed: dict, iterations: int, allow_kinds=frozenset()) -> list[str]:
    """Failure strings for one run; empty = pass. `allow_kinds`: dmatest
    result strings that may account for failures (e.g. 'prep error')."""
    fails: list[str] = []
    if not parsed["summaries"]:
        fails.append("no dmatest summary lines (did the run start?)")
    for thr, s in parsed["summaries"].items():
        kinds = parsed["failure_kinds"].get(thr, {})
        bad = {k: n for k, n in kinds.items() if k not in allow_kinds}
        if s["failures"] and (bad or not kinds):
            fails.append(f"{thr}: {s['failures']} failures {bad or '(kinds unknown)'}")
        elif kinds and s["failures"] != sum(kinds.values()):
            fails.append(f"{thr}: {s['failures']} failures but {kinds}")
        if s["tests"] != iterations:
            fails.append(f"{thr}: ran {s['tests']} of {iterations} tests")
    # 'rejected' is the driver's warning for a refused length: expected when
    # the run allows prep errors, a bug otherwise.
    trouble = [
        t
        for t in parsed["kernel_trouble"]
        if not (t == "rejected" and "prep error" in allow_kinds)
    ]
    if trouble:
        fails.append(f"kernel log: {sorted(set(trouble))}")
    return fails


def _dmatest_script(marker: str, iterations: int, buf: int) -> str:
    """Stop the previous run (releases the channel), configure, run, block on
    `wait`, print the dmesg since the marker. dmatest starts one thread per
    capability the channel advertises (copy0, xor0, and pq0 with enable_pq)."""
    return f"""set -e
cd {DMATEST_SYSFS}
echo 0 > run
echo '{marker}' > /dev/kmsg
echo {iterations} > iterations
echo {buf} > test_buf_size
echo {DMATEST_OP_TIMEOUT_MS} > timeout
echo 1 > threads_per_chan
echo {DMA_CHAN} > channel
echo 1 > run
cat wait > /dev/null
dmesg | sed -n '/{marker}/,$p'
"""


def _dma_phase(
    host,
    password,
    report,
    name,
    iterations,
    buf,
    allow_kinds=frozenset(),
    refused_fraction=0.0,
    metrics=False,
) -> bool:
    # Unique per call: `sed -n '/marker/,$p'` starts at the FIRST match, so a
    # marker reused by an earlier run replays that run's lines into this one.
    marker = f"bench-all dma {name} buf={buf} t={time.time_ns()}"
    rc, out = run_remote(
        host,
        password,
        _dmatest_script(marker, iterations, buf),
        timeout=dma_run_limit_s(iterations, refused_fraction),
    )
    if rc != 0:
        report.add(
            f"dma {name}",
            False,
            f"rc={rc}: {out.strip()[-300:]} (rc 124 = engine presumed wedged: reboot)",
        )
        return False
    parsed = parse_dmatest(out)
    fails = judge_dmatest(parsed, iterations, allow_kinds)
    detail = ", ".join(
        f"{t.split('-', 1)[-1]} {s['tests']} tests {s['failures']} fail "
        f"{s['iops']:.0f} iops"
        for t, s in sorted(parsed["summaries"].items())
    )
    report.add(f"dma {name}", not fails, "; ".join(fails) if fails else detail)
    if metrics:
        for t, s in parsed["summaries"].items():
            report.metrics[
                f"dma {DMA_CHAN} {t.split('-', 1)[-1].rstrip('0123456789')} iops"
            ] = s["iops"]
    return not fails


def dma_channel_state(text: str) -> dict:
    """Parse the channel probe: HAVE_CHAN marker, RUN=<Y|N>, INUSE=<n>."""
    run = re.search(r"^RUN=(\S*)", text, re.M)
    use = re.search(r"^INUSE=(\d+)", text, re.M)
    return {
        "have": "HAVE_CHAN" in text,
        "run": run[1] if run else "?",
        "in_use": int(use[1]) if use else None,
    }


def dma_skip_reason(state: dict, take_over: bool) -> str | None:
    """Why the DMA subtest must not start, or None. A dmatest thread outlives
    the module and holds the channel (`in_use` > 0) with `run` already N: that
    is a leaked client and only a reboot frees it (#289, #23)."""
    if not state["have"]:
        return f"no {DMA_CHAN} (al_dma not loaded?)"
    if state["run"] == "Y" and not take_over:
        return "another dmatest run is in progress"
    if state["run"] != "Y" and state["in_use"]:
        return (
            f"{DMA_CHAN} is held (in_use={state['in_use']}) with dmatest not "
            "running: a leaked client, reboot to free it; do not modprobe -r al_dma (#289)"
        )
    return None


def _dma_probe_script() -> str:
    return (
        "modprobe dmatest 2>&1; "
        f"test -d /sys/class/dma/{DMA_CHAN} && echo HAVE_CHAN; "
        f"echo RUN=$(cat {DMATEST_SYSFS}/run); "
        f"echo INUSE=$(cat /sys/class/dma/{DMA_CHAN}/in_use 2>/dev/null)"
    )


def _dma_stop(host: str, password: str) -> tuple[bool, str]:
    """`echo 0 > run` joins the dmatest threads and releases the channel.
    Waits for: kthread_stop on idle threads, ~ms. Limit DMA_STOP_TIMEOUT_S."""
    rc, out = run_remote(
        host, password, f"echo 0 > {DMATEST_SYSFS}/run", timeout=DMA_STOP_TIMEOUT_S
    )
    return rc == 0, f"rc={rc}: {out.strip()[-120:]}"


def bench_dma(
    host: str,
    password: str,
    iterations: int,
    report: Report,
    reload: bool = False,
    pq: bool = False,
    take_over: bool = True,
) -> None:
    """`take_over` False (--idle): never stop a dmatest run that is not ours."""
    quick = DMA_SSH_CONNECT_S + DMA_SLACK_S
    # Waits for: modprobe + sysfs reads, ms. Limit = connect + slack.
    rc, out = run_remote(host, password, _dma_probe_script(), timeout=quick)
    state = dma_channel_state(out)
    if state["run"] == "Y" and take_over:
        ok, why = _dma_stop(host, password)
        if not ok:
            report.add(
                "dma",
                True,
                f"SKIPPED: could not stop the previous dmatest run in "
                f"{DMA_STOP_TIMEOUT_S}s ({why}); a thread is stuck in the engine, "
                "reboot. Do not modprobe -r al_dma (#289)",
            )
            return
        rc, out = run_remote(host, password, _dma_probe_script(), timeout=quick)
        state = dma_channel_state(out)
    reason = dma_skip_reason(state, take_over)
    if reason:
        report.add("dma", True, f"SKIPPED: {reason}: {out.strip()[-150:]}")
        return
    try:
        _bench_dma_phases(host, password, iterations, report, reload, pq, quick)
    finally:
        ok, why = _dma_stop(host, password)
        if not ok:
            report.add(
                "dma stop",
                False,
                f"dmatest would not stop ({why}): engine presumed wedged, reboot",
            )


def _bench_dma_phases(host, password, iterations, report, reload, pq, quick) -> None:
    # 8 KiB: pq0 (on by default, #169) refuses Q ops over 8 KiB
    ok = _dma_phase(host, password, report, "copy+xor", iterations, 8192, metrics=True)
    ok = ok and _dma_phase(
        host,
        password,
        report,
        "oversize",
        min(iterations, DMA_REFUSAL_ITERATIONS),
        131072,
        allow_kinds={"prep error"},
        refused_fraction=0.9,  # xor: 87.5% of lengths 1..131072 exceed 16 KiB
    )
    if ok and reload:
        # Waits for: rmmod/modprobe, ~ms each. Limit = connect + slack.
        opt = "enable_pq=1" if pq else "enable_pq=0"
        rc, out = run_remote(
            host,
            password,
            f"echo 0 > {DMATEST_SYSFS}/run; rmmod al_dma && modprobe al_dma {opt}",
            timeout=quick,
        )
        report.add("dma reload", rc == 0, out.strip()[-200:] or "rmmod+modprobe ok")
        # With PQ the channel gets a pq0 thread, and 16 KiB would make it
        # refuse half its ops (100 ms dmatest sleep each): pq-8k is the
        # after-reload check there.
        ok = rc == 0 and (
            pq or _dma_phase(host, password, report, "after-reload", iterations, 16384)
        )
    if ok and pq:
        ok = _dma_phase(host, password, report, "pq-8k", iterations, 8192)
        ok = ok and _dma_phase(
            host,
            password,
            report,
            "pq-16k",
            min(iterations, DMA_REFUSAL_ITERATIONS),
            16384,
            allow_kinds={"prep error"},
            refused_fraction=0.5,  # pq: lengths over 8 KiB are half of 1..16384
        )


# ======== al_ssm through dm-crypt (opt-in: --ssm) ========
# The only path AF_ALG cannot mask (#267). Opt-in: it drives the code under
# open #300 / #182, which can leave a writer in D state until a reboot.

SSM_MAP = "alssm-stress"
SSM_BACKING = "/var/tmp/alssm-stress.img"
SSM_PATTERN = "/dev/shm/alssm-stress.pat"
# Expected: 64 MiB write+read through the engine at the 235 MiB/s CE figure
# (#182) is ~0.6 s; 8x margin -> 5 s per phase, 120 s for the suite. On expiry
# the call returns rc 124 and the phase FAILs (a writer may be in D state).
SSM_SSH_TIMEOUT_S = 120
# Quiesce: all completions land within the 500 us inline window or one 100 us
# worker cycle; a 64-deep queue drains in < 100 ms. One poll = one ssh round
# trip (~50 ms); 40 polls ~ 2 s = 20x. On expiry: FAIL (#300/#182).
SSM_QUIESCE_POLLS = 40

_SSM_FIELD = re.compile(r"(\w+):\s+(\S+)")


def parse_ssm_diag(text: str) -> dict[str, str]:
    """`key: value` pairs from `devlink health diagnose ... reporter ssm`."""
    return dict(_SSM_FIELD.findall(text))


def find_ssm_bdf(show_text: str) -> str | None:
    """BDF of the ssm reporter from `devlink health show` output."""
    m = re.search(r"pci/(\S+):\s+reporter ssm\b", show_text)
    return m.group(1) if m else None


def judge_ssm(before: dict[str, str], after: dict[str, str], cmp_ok: bool) -> list[str]:
    """Failure strings for one dm-crypt run; empty = pass."""
    fails = []
    if not cmp_ok:
        fails.append("data mismatch or writer failed (cmp)")
    if after.get("in_flight") != "0" or after.get("backlog") != "0":
        fails.append(
            f"no quiesce: in_flight={after.get('in_flight')} "
            f"backlog={after.get('backlog')} (#300/#182)"
        )
    try:
        delta = {
            k: int(after[k]) - int(before[k])
            for k in ("submitted", "completed", "errors")
        }
    except (KeyError, ValueError):
        return [*fails, f"diagnose output lacks counters: {sorted(after)}"]
    if delta["submitted"] <= 0:
        fails.append("engine saw no ops: dm-crypt used another driver")
    if delta["completed"] != delta["submitted"]:
        fails.append(
            f"completed {delta['completed']} != submitted {delta['submitted']}"
        )
    if delta["errors"] != 0:
        fails.append(f"engine reported {delta['errors']} errors")
    return fails


def _ssm_setup_script(mib: int, key_hex: str) -> str:
    return f"""set -e
head -c {mib * 1024 * 1024} /dev/urandom > {SSM_PATTERN}
truncate -s {mib}M {SSM_BACKING}
LOOP=$(losetup --find --show {SSM_BACKING})
echo "loop=$LOOP"
dmsetup create {SSM_MAP} --table "0 {mib * 2048} crypt capi:xts-aes-al-ssm-plain64 {key_hex} 0 $LOOP 0"
"""


def _ssm_writers_script(writers: int, mib: int) -> str:
    per = mib * 256 // writers  # 4 KiB blocks per writer
    return f"""set -e
for i in $(seq 0 {writers - 1}); do
  dd if={SSM_PATTERN} of=/dev/mapper/{SSM_MAP} bs=4k seek=$((i*{per})) skip=$((i*{per})) \\
     count={per} oflag=direct conv=notrunc status=none &
done
wait
dd if=/dev/mapper/{SSM_MAP} bs=4k count=$(({per}*{writers})) iflag=direct status=none \\
  | cmp -n $(({per}*{writers}*4096)) - {SSM_PATTERN} && echo CMP_OK
"""


def _ssm_teardown_script() -> str:
    return (
        f"dmsetup remove {SSM_MAP} 2>&1; "
        f"for l in $(losetup -j {SSM_BACKING} -O NAME -n); do losetup -d $l; done; "
        f"rm -f {SSM_BACKING} {SSM_PATTERN}"
    )


def bench_ssm(
    host: str,
    password: str,
    report: Report,
    writers: int = 4,
    mib: int = 64,
    unbind: bool = False,
) -> None:
    def remote(script: str) -> tuple[int, str]:
        return run_remote(host, password, script, timeout=SSM_SSH_TIMEOUT_S)

    rc, out = remote("devlink health show")
    bdf = find_ssm_bdf(out)
    if rc != 0 or not bdf:
        report.add(
            "ssm",
            True,
            f"SKIPPED: no ssm devlink reporter (al_ssm loaded?): {out[-200:]}",
        )
        return

    def diag() -> dict[str, str]:
        rc, out = remote(f"devlink health diagnose pci/{bdf} reporter ssm")
        return parse_ssm_diag(out) if rc == 0 else {}

    key = secrets.token_hex(64)  # aes-xts 512-bit key; fresh per run
    before = diag()
    try:
        rc, out = remote(_ssm_setup_script(mib, key))
        if rc != 0:
            report.add("ssm setup", False, f"rc={rc}: {out.strip()[-200:]}")
            return
        if unbind:
            remote(
                f"({_ssm_writers_script(writers, mib)}) & "
                f"echo {bdf} > /sys/bus/pci/drivers/al_ssm/unbind; wait"
            )
            report.add(
                "ssm unbind under load",
                True,
                "survived; check dmesg for KASAN/DMA-API (#301)",
            )
            return
        rc, out = remote(_ssm_writers_script(writers, mib))
        after = diag()
        for _ in range(SSM_QUIESCE_POLLS):
            if after.get("in_flight") == "0" and after.get("backlog") == "0":
                break
            after = diag()
        fails = judge_ssm(before, after, "CMP_OK" in out)
        detail = ", ".join(
            f"{k} {after.get(k, '?')}" for k in ("submitted", "completed", "errors")
        )
        report.add(
            f"ssm dm-crypt {writers}x{mib // writers} MiB",
            not fails,
            "; ".join(fails) if fails else detail,
        )
    finally:
        rc, out = remote(_ssm_teardown_script())
        if rc != 0:
            report.add("ssm teardown", False, f"rc={rc}: {out.strip()[-200:]}")


# ======== md RAID5/6 on loop devices over tmpfs (opt-in: --md) ========
# Not a disk test: members are /dev/shm files, so this exercises md's
# async_tx path (XOR / PQ through al_dma when it advertises them) and checks
# the result against md's own software check and a degraded read (#319).

MD_DEV = "/dev/md66"
MD_DIR = "/dev/shm/alssm-md"
MD_PATTERN = "/dev/shm/alssm-md.pat"
MD_DMA_BDF = "0000:00:05.0"
# Expected: 6 x 64 MiB members, 128 MiB written/read/checked at >= 20 MiB/s
# (software floor) ~ 20 s for the level; 3x margin -> 120 s ssh limit. On
# expiry rc 124: phase FAILs, box may need a reboot.
MD_SSH_TIMEOUT_S = 120
MD_LEVELS = {"5": (6, 1), "6": (6, 2)}  # level -> (members, members to fail)
_MD_FIELD = re.compile(r"(\w+):\s+(\S+)")


def judge_md(out: str, before: dict[str, str], after: dict[str, str]) -> list[str]:
    """Failure strings for one md level; empty = pass. `out` carries the
    markers CMP_OK, DEGRADED_OK, MISMATCH=<n> printed by the remote script."""
    fails = []
    if "CMP_OK" not in out:
        fails.append("readback differs from what was written")
    if "DEGRADED_OK" not in out:
        fails.append("degraded readback differs")
    m = re.search(r"MISMATCH=(\d+)", out)
    if not m or int(m[1]) != 0:
        fails.append(f"md check mismatch_cnt={m[1] if m else '?'}")
    try:
        sub = int(after["submitted"]) - int(before["submitted"])
        err = int(after["errors"]) - int(before["errors"])
    except (KeyError, ValueError):
        return [*fails, "dma diagnose lacks counters"]
    if sub <= 0:
        fails.append("al_dma saw no ops: md used the CPU")
    if err:
        fails.append(f"al_dma reported {err} errors")
    return fails


def _md_script(level: str, members: int, nfail: int) -> str:
    devs = " ".join(f"/dev/loop2{i}" for i in range(members))
    failed = " ".join(f"/dev/loop2{i}" for i in range(nfail))
    return f"""set -e
cleanup() {{ mdadm --stop {MD_DEV} >/dev/null 2>&1; for i in $(seq 0 {members - 1}); do
  losetup -d /dev/loop2$i 2>/dev/null; done; rm -rf {MD_DIR} {MD_PATTERN}; }}
trap cleanup EXIT
mkdir -p {MD_DIR}
head -c $((128*1024*1024)) /dev/urandom > {MD_PATTERN}
for i in $(seq 0 {members - 1}); do truncate -s 64M {MD_DIR}/d$i; losetup /dev/loop2$i {MD_DIR}/d$i; done
mdadm --create {MD_DEV} --run --level={level} --raid-devices={members} --chunk=64 --assume-clean {devs} >/dev/null 2>&1
dd if={MD_PATTERN} of={MD_DEV} bs=1M oflag=direct status=none
cmp -n $((128*1024*1024)) {MD_DEV} {MD_PATTERN} && echo CMP_OK
echo check > /sys/block/md66/md/sync_action
mdadm --wait {MD_DEV} || true
echo MISMATCH=$(cat /sys/block/md66/md/mismatch_cnt)
mdadm {MD_DEV} --fail {failed} >/dev/null 2>&1
echo 3 > /proc/sys/vm/drop_caches
cmp -n $((128*1024*1024)) {MD_DEV} {MD_PATTERN} && echo DEGRADED_OK
"""


def bench_md(host: str, password: str, report: Report) -> None:
    def remote(script: str) -> tuple[int, str]:
        return run_remote(host, password, script, timeout=MD_SSH_TIMEOUT_S)

    def diag() -> dict[str, str]:
        rc, out = remote(f"devlink health diagnose pci/{MD_DMA_BDF} reporter dma")
        return dict(_MD_FIELD.findall(out)) if rc == 0 else {}

    for level, (members, nfail) in MD_LEVELS.items():
        before = diag()
        rc, out = remote(_md_script(level, members, nfail))
        after = diag()
        fails = judge_md(out, before, after)
        if rc not in (0, 1):  # cmp failure exits 1 under set -e
            fails.append(f"rc={rc} (124 = hang, reboot)")
        detail = (
            f"submitted +{int(after.get('submitted', 0)) - int(before.get('submitted', 0))}"
            if not fails
            else "; ".join(fails)
        )
        report.add(f"md raid{level} loop/tmpfs (not a disk test)", not fails, detail)


# ======== Memory + CPU stress (opt-in: --stress) ========
# memtester is memtest86-style over an mmap'd region; stress-ng loads CPU, VM
# and cache. Stability / thermal check, not a throughput number. Needs both on
# the box; bench-all does not install packages.

STRESS_MEMTESTER_MB = (
    256  # big enough to exercise the controller, small enough not to OOM
)


def bench_stress(host: str, password: str, report: Report, secs: int = 60) -> None:
    quick = DMA_SSH_CONNECT_S + DMA_SLACK_S
    rc, out = run_remote(
        host,
        password,
        "command -v memtester >/dev/null && command -v stress-ng >/dev/null && echo HAVE",
        timeout=quick,
    )
    if "HAVE" not in out:
        report.add(
            "stress",
            True,
            "SKIPPED: memtester/stress-ng missing on the box (dnf install memtester stress-ng)",
        )
        return
    # Waits for: one memtester pass, a few s/MB worst case -> 2 s/MB, min 120 s.
    limit = max(120, STRESS_MEMTESTER_MB * 2)
    rc, out = run_remote(
        host,
        password,
        f"memtester {STRESS_MEMTESTER_MB}M 1 2>&1 | tail -40",
        timeout=limit,
    )
    report.add(
        f"stress memtester {STRESS_MEMTESTER_MB}M",
        rc == 0 and "FAILURE" not in out,
        out.strip().splitlines()[-1] if out.strip() else f"rc={rc}",
    )
    # --cpu 0 = one CPU stressor per online core. Waits for: --timeout secs.
    rc, out = run_remote(
        host,
        password,
        f"stress-ng --cpu 0 --vm 2 --vm-bytes 256M --cache 2 --timeout {secs}s "
        "--metrics-brief 2>&1 | tail -30",
        timeout=secs + 120,
    )
    report.add(
        f"stress stress-ng {secs}s",
        rc == 0 and "successful run completed" in out.lower(),
        out.strip().splitlines()[-1] if out.strip() else f"rc={rc}",
    )


# ======== Baseline, findings and snapshot diffing (pure) ========

# Stored baseline: the metrics a known-good run produced. --idle compares each
# cycle against it; --save-baseline rewrites it from an attended run.
BASELINE = Path("bench-history/baseline.json")
# Allowed drop below baseline, as a fraction. Default = --compare's 10%.
# dma: dmatest iops move with CPU scheduling on the 4-core box and the
# baseline is one run, so 20%. link speed: any downshift is a finding.
DMA_TOLERANCE = 0.20
LINK_TOLERANCE = 0.0


@dataclass(frozen=True)
class Finding:
    key: str  # stable identity: the same key is the same problem
    text: str
    hard: bool = True  # False: a metric regression, needs confirming


def tolerance_for(name: str) -> float:
    if name.startswith("dma "):
        return DMA_TOLERANCE
    if name.startswith("link ") or name.endswith(" link"):
        return LINK_TOLERANCE
    return REGRESSION_THRESHOLD


def load_baseline(path: Path) -> dict[str, float]:
    """The metrics of a baseline or of any snapshot; {} when there is none."""
    try:
        data = json.loads(path.read_text())
    except (OSError, json.JSONDecodeError):
        return {}
    return {k: float(v) for k, v in data.get("metrics", {}).items()}


def find_regressions(
    metrics: dict[str, float], baseline: dict[str, float]
) -> list[Finding]:
    """A metric more than its tolerance below baseline. Only drops count; a
    metric absent from this run is the failing check's business."""
    out = []
    for name, base in sorted(baseline.items()):
        cur = metrics.get(name)
        if cur is None or base <= 0:
            continue
        tol = tolerance_for(name)
        if cur < base * (1 - tol):
            pct = (cur - base) / base * 100
            out.append(
                Finding(
                    f"regress:{name}",
                    f"{name}: {cur:.1f} vs baseline {base:.1f} "
                    f"({pct:+.1f}%, limit -{tol * 100:.0f}%)",
                    hard=False,
                )
            )
    return out


def failure_findings(checks: list[tuple[str, bool, str]]) -> list[Finding]:
    return [
        Finding(f"fail:{name}", f"{name}: {detail}")
        for name, ok, detail in checks
        if not ok
    ]


_WEDGE_SIGNS = ("rc=124", "timed out after", "presumed wedged")


def is_wedged(checks: list[tuple[str, bool, str]]) -> bool:
    """A failed check whose detail says an ssh call hit its limit or the
    engine is presumed wedged: piling on more load will not help."""
    return any(
        not ok and any(sign in detail for sign in _WEDGE_SIGNS)
        for _, ok, detail in checks
    )


class ChangeTracker:
    """Report on change. A hard finding is reported the first cycle it
    appears; a regression only when it has been present `confirm` cycles in a
    row. Nothing is repeated while it persists; a finding that goes away is
    reported once as cleared."""

    def __init__(self, confirm: int = 2) -> None:
        self.confirm = confirm
        self.streak: dict[str, int] = {}
        self.reported: set[str] = set()

    def update(self, findings: list[Finding]) -> tuple[list[Finding], list[str]]:
        now = {f.key: f for f in findings}
        new = []
        for key, f in now.items():
            self.streak[key] = self.streak.get(key, 0) + 1
            if key not in self.reported and (
                f.hard or self.streak[key] >= self.confirm
            ):
                self.reported.add(key)
                new.append(f)
        cleared = sorted(k for k in self.reported if k not in now)
        for key in list(self.streak):
            if key not in now:
                del self.streak[key]
        self.reported -= set(cleared)
        return new, cleared


def compare_metrics(
    a: dict[str, float], b: dict[str, float], threshold: float = REGRESSION_THRESHOLD
) -> list[tuple[str, float | None, float | None, float, bool]]:
    """(name, before, after, percent change, regressed) per metric in either."""
    rows = []
    for k in sorted(set(a) | set(b)):
        va, vb = a.get(k), b.get(k)
        if va is None or vb is None:
            rows.append((k, va, vb, 0.0, False))
            continue
        pct = (vb - va) / va * 100 if va else 0.0
        rows.append((k, va, vb, pct, pct <= -threshold * 100))
    return rows


# ======== Idle detection (pure parsing; the I/O is in probe_reasons) ========

# --idle waits for the box to be otherwise unused. Thresholds and their basis:
# 1-min load: 0.23 on 2026-10-11 with a console and an ssh login attached
# (4 cores); one busy core is 1.0, and a task wedged in D state sits at 1.0
# for good, so 0.75 reads both as busy.
IDLE_MAX_LOAD1 = 0.75
# A login whose tty was last touched under 300 s ago is a human at work.
IDLE_SESSION_QUIET_S = 300
# Cycle gap: a cycle is ~2 min of load; after 5 min the 1-min load average
# has decayed to ~0, so the next probe does not see our own cycle.
IDLE_GAP_S = 300
# Busy/unreachable: re-probe each minute (one ssh round trip, negligible load).
IDLE_RETRY_S = 60
# 30 busy cycles in a row (~30 min) is itself worth one line.
IDLE_STARVED_CYCLES = 30
# A regression must show in 2 consecutive cycles: one noisy run is not news.
IDLE_CONFIRM_CYCLES = 2

# Box processes that mean someone is using it (by comm).
BOX_BUSY_COMMS = frozenset(
    {
        "iperf3", "fio", "badblocks", "memtester", "stress-ng", "dd", "hdparm",
        "rsync", "scp", "dnf", "rpm", "modprobe", "insmod", "rmmod", "depmod",
        "dmsetup", "cryptsetup", "losetup", "nandwrite", "flash_erase", "nanddump",
        "mkfs.ext4", "fsck", "e2fsck", "tar",
    }
)  # fmt: skip
_BOX_DMATEST_THREAD = re.compile(r"^dma\d+chan\d+-")

IDLE_PROBE_SCRIPT = """echo '@@now'; date +%s
echo '@@load'; cat /proc/loadavg
echo '@@dmatest'; cat /sys/module/dmatest/parameters/run 2>/dev/null || echo absent
echo '@@procs'; ps -eo comm=
echo '@@sessions'; for t in $(who | awk '{print $2}'); do echo "$t $(stat -c %X /dev/$t 2>/dev/null)"; done
"""

# Dev-host work that must not be fought: deploys, flashes, other benchmarks,
# builds. The always-on iperf server (:5701) is only busy with a client on it.
LOCAL_BUSY = re.compile(
    r"dev\.py\s+(deploy-ssd|publish-fedora|flash\S*|netboot\S*|power-cycle|soak-test"
    r"|bench-all|uboot-test|ram-boot\S*|migrate\S*|build\S*|upgrade\S*)"
    r"|scripts/(deploy-\S+|publish-fedora|flash-\S+|netboot|ram-boot-deploy"
    r"|power-cycle|soak-test|bench-all|upgrade-ladder|uboot-test|migrate-\S+"
    r"|nand-\S+|build-\S+)"
    r"|\biperf3\s+-c\b"
)
IPERF_SERVER_PORT = 5701  # scripts/iperf-server.py


def parse_probe(text: str) -> dict | None:
    sec = parse_sections(text)
    try:
        now = int(sec["now"])
        load1 = float(sec["load"].split()[0])
    except (KeyError, ValueError, IndexError):
        return None
    sessions = []
    for line in sec.get("sessions", "").splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[1].isdigit():
            sessions.append((parts[0], now - int(parts[1])))
    return {
        "load1": load1,
        "dmatest": sec.get("dmatest", "").strip(),
        "procs": sec.get("procs", "").split(),
        "sessions": sessions,
    }


def box_busy_reasons(
    probe: dict, check_load: bool = True, allow_sessions: bool = False
) -> list[str]:
    """Why the box is not idle; empty = idle. `check_load` is False between
    the subtests of a running cycle, where the load is our own."""
    why = []
    if check_load and probe["load1"] > IDLE_MAX_LOAD1:
        why.append(f"load {probe['load1']:.2f} > {IDLE_MAX_LOAD1}")
    if probe["dmatest"] == "Y":
        why.append("a dmatest run is in progress")
    procs = set(probe["procs"])
    busy = sorted(procs & BOX_BUSY_COMMS)
    if busy:
        why.append(f"box processes: {', '.join(busy)}")
    if any(_BOX_DMATEST_THREAD.match(p) for p in procs):
        why.append("dmatest threads exist")
    if not allow_sessions:
        for tty, idle_s in probe["sessions"]:
            if idle_s < IDLE_SESSION_QUIET_S:
                why.append(f"session on {tty} active {max(idle_s, 0)} s ago")
    return why


def local_busy_reasons(ps_text: str, ss_text: str, own_pids: set[int]) -> list[str]:
    """`ps -eo pid=,args=` and `ss -Htn state established` output on the dev
    host, as reasons. Other --idle runs are ignored; the lock handles those."""
    why = []
    for line in ps_text.splitlines():
        pid_s, _, args = line.strip().partition(" ")
        if not pid_s.isdigit() or int(pid_s) in own_pids:
            continue
        if "bench-all" in args and "--idle" in args:
            continue
        m = LOCAL_BUSY.search(args)
        if m:
            why.append(f"dev host: {m.group(0)[:60]}")
    if ss_text.strip():
        why.append(
            f"an iperf3 client is connected to the dev host :{IPERF_SERVER_PORT}"
        )
    return sorted(set(why))


def interruptible_wait(
    stop: threading.Event, seconds: float, poll_s: float = 1.0
) -> None:
    """Wait up to `seconds`, re-checking `stop` every `poll_s`. Ctrl-C lands
    in Event.wait, so this is a poll loop, not a blind sleep."""
    deadline = time.monotonic() + seconds
    while not stop.is_set():
        left = deadline - time.monotonic()
        if left <= 0:
            return
        stop.wait(min(poll_s, left))


class CycleInterrupted(Exception):
    """The box stopped being idle part-way through a cycle; discard it."""

    def __init__(self, reasons: list[str]) -> None:
        super().__init__("; ".join(reasons))
        self.reasons = reasons


class IdleRunner:
    """One --idle cycle at a time. The collaborators are injected so the
    policy (skip, discard, report-on-change, stop on a wedge) runs offline."""

    def __init__(
        self, probe, suite, emit, log, baseline, starved_after=IDLE_STARVED_CYCLES
    ):
        self.probe = probe  # (check_load: bool) -> list[str] of busy reasons
        self.suite = suite  # (gate) -> Report; may raise CycleInterrupted
        self.emit = emit  # a finding worth the terminal
        self.log = log  # everything else
        self.baseline = baseline
        self.tracker = ChangeTracker(IDLE_CONFIRM_CYCLES)
        self.starved_after = starved_after
        self.cycle = 0
        self.skips = 0
        self.starved = False

    def step(self) -> str:
        """One cycle: 'ran', 'skipped', 'interrupted' or 'wedged'."""
        self.cycle += 1
        n = self.cycle
        reasons = self.probe(True)
        if reasons:
            self.skips += 1
            self.log(
                f"cycle {n}: skipped ({self.skips} in a row): {'; '.join(reasons)}"
            )
            if self.skips == self.starved_after:
                self.starved = True
                self.emit(
                    f"STARVED not idle for {self.skips} cycles: {'; '.join(reasons)}"
                )
            return "skipped"
        if self.starved:
            self.emit(f"IDLE again after {self.skips} skipped cycles")
            self.starved = False
        self.skips = 0
        try:
            report = self.suite(lambda: self.probe(False))
        except CycleInterrupted as e:
            self.log(f"cycle {n}: interrupted, results discarded: {e}")
            return "interrupted"
        findings = failure_findings(report.checks) + find_regressions(
            report.metrics, self.baseline
        )
        new, cleared = self.tracker.update(findings)
        for f in new:
            self.emit(f"{'FAIL' if f.hard else 'REGRESSION'} {f.text}")
        for key in cleared:
            self.emit(f"RECOVERED {key}")
        bad = [f for f in findings]
        self.log(
            f"cycle {n}: {len(report.checks)} checks, {len(bad)} findings, "
            f"{len(new)} reported, {len(cleared)} cleared"
        )
        for f in bad:
            self.log(f"  {f.key}: {f.text}")
        if bad or not self.baseline:
            self.log("  metrics: " + json.dumps(report.metrics, sort_keys=True))
        if is_wedged(report.checks):
            self.emit(
                "WEDGED the box or the engine stopped answering: stopping, reboot it"
            )
            return "wedged"
        return "ran"


# ======== Orchestration ========


def now_iso() -> str:
    return datetime.datetime.now().astimezone().isoformat(timespec="seconds")


def log_line(msg: str) -> None:
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(f"{now_iso()}  {msg}\n")


def run_subtests(
    args,
    host: str,
    report: Report,
    gate=None,
    health_state: HealthState | None = None,
    take_over: bool = True,
) -> None:
    """Run the selected subtests. `gate()` (--idle) returns busy reasons and is
    checked before each one; any reason aborts with CycleInterrupted."""

    def check() -> None:
        reasons = gate() if gate else []
        if reasons:
            raise CycleInterrupted(reasons)

    pw = args.password
    if not args.skip_health:
        check()
        bench_health(host, pw, report, health_state)
    if not args.skip_eth:
        check()
        bench_ethernet(host, pw, args.eth_duration, report)
    if not args.skip_crypto:
        check()
        bench_crypto(host, pw, args.crypto_mb, report)
    if not args.skip_cpu:
        check()
        bench_cpu(host, pw, report)
    if not args.skip_disk:
        check()
        bench_disks(host, pw, _box_disks(host, pw, "sata"), "sata", report)
    if not args.skip_usb:
        check()
        bench_disks(host, pw, _box_disks(host, pw, "usb"), "usb", report)
    if args.usb_fio:
        check()
        bench_usb_fio(
            host, pw, report, runtime=args.usb_fio_runtime, write=args.usb_fio_write
        )
    if args.pool_fio:
        check()
        bench_pool_fio(host, pw, report, args.pool_fio, runtime=args.pool_fio_runtime)
    if args.pool_crypt:
        check()
        bench_pool_crypt(host, pw, report, args.pool_crypt)
    if args.pool_nfs:
        check()
        bench_pool_nfs(host, pw, report, args.pool_nfs, runtime=args.pool_fio_runtime)
    if args.btrfs_raw:
        for ser in args.btrfs_raw:
            bench_btrfs_raw(host, pw, report, ser)
    for cfg in args.btrfs_config or []:
        csum, _, mopts = cfg.partition(":")
        if csum not in BTRFS_CSUMS:
            report.add("btrfs-mkfs", False, f"unknown csum {csum}")
        elif btrfs_mkfs(
            host, pw, args.btrfs_serials, csum, mopts, report, args.btrfs_crypt
        ):
            bench_btrfs(
                host,
                pw,
                report,
                args.btrfs_data,
                args.btrfs_runtime,
                args.btrfs_buffered,
            )
    if args.btrfs_mirror and not args.btrfs_config:
        bench_btrfs(
            host,
            pw,
            report,
            args.btrfs_data,
            args.btrfs_runtime,
            args.btrfs_buffered,
            args.btrfs_mnt,
        )
    if args.net_ceiling:
        bench_net_ceiling(host, pw, report)
    if args.btrfs_readspread:
        bench_btrfs_readspread(host, pw, report)
    for proto in ("nfs", "smb"):
        if getattr(args, proto):
            bench_shares(host, pw, report, proto, args.share_targets, args.shares_size)
    if args.hash:
        bench_hash(host, pw, report)
        bench_btrfs_ram(host, pw, report)
    if args.crypt_impls:
        bench_crypt_impls(host, pw, report, stats=args.crypt_stats)
    if args.crypt_perf:
        bench_crypt_perf(host, pw, report)
    if not args.skip_dma:
        check()
        bench_dma(
            host,
            pw,
            args.dma_iterations,
            report,
            reload=args.dma_reload,
            pq=args.dma_pq,
            take_over=take_over,
        )
    if args.ssm:
        bench_ssm(
            host,
            pw,
            report,
            writers=args.ssm_writers,
            mib=args.ssm_mib,
            unbind=args.ssm_unbind_under_load,
        )
    if args.md:
        bench_md(host, pw, report)
    if args.stress:
        bench_stress(host, pw, report, secs=args.stress_secs)


def snapshot_of(report: Report, host: str) -> dict:
    commit = subprocess.run(
        ["git", "rev-parse", "--short", "HEAD"],
        capture_output=True,
        text=True,
        check=False,
    ).stdout.strip()
    dirty = subprocess.run(
        ["git", "status", "--porcelain"], capture_output=True, text=True, check=False
    ).stdout.strip()
    return {
        "timestamp": now_iso(),
        "commit": commit + ("-dirty" if dirty else ""),
        "host": host,
        "kernel": report.info.get("kernel", ""),
        "checks": [{"name": n, "ok": ok, "detail": d} for n, ok, d in report.checks],
        "metrics": report.metrics,
        "info": report.info,
        "all_ok": all(ok for _, ok, _ in report.checks),
    }


def run_suite(args) -> dict:
    host = args.host or locate_woomera()
    print(f"# woomera at {host}", file=sys.stderr)
    report = Report()
    run_subtests(args, host, report)
    return snapshot_of(report, host)


def do_compare(path_a: Path, path_b: Path) -> int:
    a = json.loads(path_a.read_text())
    b = json.loads(path_b.read_text())
    print(f"A: {path_a} ({a['timestamp']}, {a['commit']})")
    print(f"B: {path_b} ({b['timestamp']}, {b['commit']})")
    print()
    regressions = 0
    for k, va, vb, pct, bad in compare_metrics(a["metrics"], b["metrics"]):
        if va is None or vb is None:
            print(f"  {'?':>8}  {k}: missing in {'A' if va is None else 'B'}")
            continue
        regressions += bad
        print(
            f"  {pct:+7.1f}%  {k}: {va:.1f} -> {vb:.1f}{' <-- REGRESSION' if bad else ''}"
        )
    print()
    print(
        f"{regressions} regression(s) >= {REGRESSION_THRESHOLD * 100:.0f}%"
        if regressions
        else "no regressions"
    )
    return 1 if regressions else 0


# ======== Idle mode (--idle) ========


def _local(cmd: list[str]) -> str:
    # Waits for: ps / ss on this host, ms. 5 s = thousands of times that.
    try:
        return subprocess.run(
            cmd, capture_output=True, text=True, check=False, timeout=5
        ).stdout
    except subprocess.TimeoutExpired:
        return ""


def probe_reasons(
    host: str, password: str, check_load: bool, allow_sessions: bool
) -> list[str]:
    """Why the box (or the dev host) is busy now; empty = go ahead."""
    rc, out = run_remote(
        host, password, IDLE_PROBE_SCRIPT, timeout=DMA_SSH_CONNECT_S + DMA_SLACK_S
    )
    probe = parse_probe(out) if rc == 0 else None
    if probe is None:
        return [f"box unreachable or probe failed (rc={rc})"]
    why = box_busy_reasons(probe, check_load, allow_sessions)
    ps = _local(["ps", "-eo", "pid=,args="])
    ss = _local(
        ["ss", "-Htn", "state", "established", f"( sport = :{IPERF_SERVER_PORT} )"]
    )
    return why + local_busy_reasons(ps, ss, {os.getpid()})


def idle_cleanup(host: str, password: str, dma: bool) -> None:
    """Leave nothing running: stop dmatest (frees the channel; only when this
    cycle was to run it, never someone else's run) and our iperf3 servers.
    Each call is bounded; failures are logged, not raised."""
    if dma:
        ok, why = _dma_stop(host, password)
        if not ok:
            log_line(f"cleanup: dmatest would not stop ({why}); engine presumed wedged")
    run_remote(
        host,
        password,
        "pkill -f '^iperf3 -s -p 56' 2>/dev/null; true",
        timeout=DMA_SSH_CONNECT_S + DMA_SLACK_S,
    )


def run_idle(args) -> int:
    LOCK.parent.mkdir(parents=True, exist_ok=True)
    lock = LOCK.open("w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        print(f"another --idle run holds {LOCK}", file=sys.stderr)
        return 1

    def on_term(signum, frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, on_term)
    baseline = load_baseline(args.baseline)
    health_state = HealthState()
    health_state.baseline_first_look = True
    stop = threading.Event()

    def host_now() -> str | None:
        return args.host or _box.locate()

    def probe(check_load: bool) -> list[str]:
        host = host_now()
        if not host:
            return ["box not found on the LAN"]
        return probe_reasons(host, args.password, check_load, args.idle_allow_sessions)

    def suite(gate) -> Report:
        host = host_now()
        if not host:
            raise CycleInterrupted(["box not found on the LAN"])
        report = Report(echo=False)
        try:
            if health_state.mark is None:
                mark_dmesg(host, args.password, health_state, now_iso())
            run_subtests(
                args,
                host,
                report,
                gate=gate,
                health_state=health_state,
                take_over=False,
            )
        finally:
            idle_cleanup(host, args.password, not args.skip_dma)
        mark_dmesg(host, args.password, health_state, now_iso())
        Path("tmp").mkdir(exist_ok=True)
        Path("tmp/bench-idle-last.json").write_text(
            json.dumps(snapshot_of(report, host), indent=2)
        )
        return report

    def emit(msg: str) -> None:
        line = f"{now_iso()}  {msg}"
        print(line, flush=True)
        log_line(msg)

    runner = IdleRunner(probe, suite, emit, log_line, baseline)
    log_line(
        f"idle mode start: baseline {args.baseline} ({len(baseline)} metrics), "
        f"gap {args.idle_gap}s, retry {args.idle_retry}s, cycles {args.idle_cycles or 'unbounded'}"
    )
    if not baseline:
        log_line(
            f"idle mode: no baseline at {args.baseline}; failures only, no regressions"
        )
    try:
        while True:
            outcome = runner.step()
            if outcome == "wedged":
                return 2
            if args.idle_cycles and runner.cycle >= args.idle_cycles:
                return 0
            interruptible_wait(
                stop, args.idle_gap if outcome == "ran" else args.idle_retry
            )
    except KeyboardInterrupt:
        log_line("idle mode: interrupted, exiting")
        return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--host", help="woomera's address (default: auto-locate by MAC OUI)"
    )
    ap.add_argument(
        "--password",
        default=DEFAULT_ROOT_PASSWORD,
        help='root password; "" = ssh key auth',
    )
    ap.add_argument("--skip-health", action="store_true")
    ap.add_argument("--skip-eth", action="store_true")
    ap.add_argument("--skip-crypto", action="store_true")
    ap.add_argument("--skip-cpu", action="store_true")
    ap.add_argument("--skip-disk", action="store_true")
    ap.add_argument("--skip-usb", action="store_true")
    ap.add_argument("--skip-dma", action="store_true")
    ap.add_argument(
        "--usb-fio",
        action="store_true",
        help="fio --direct=1 on every USB disk + the SATA SSD, read-only (#360)",
    )
    ap.add_argument("--usb-fio-runtime", type=int, default=FIO_RUNTIME_S)
    ap.add_argument(
        "--pool-fio",
        metavar="POOL",
        help="fio on temporary datasets POOL/bench (8G, incompressible), destroyed after",
    )
    ap.add_argument(
        "--pool-nfs",
        metavar="POOL",
        help="fio over NFS (box 10G address) to a temporary POOL/bench/nfs share",
    )
    ap.add_argument(
        "--pool-crypt",
        metavar="POOL",
        help="4 GiB dd write into temporary POOL/benchcrypt/{off,gcm,ccm} datasets (#368)",
    )
    ap.add_argument("--pool-fio-runtime", type=int, default=POOL_FIO_RUNTIME_S)
    ap.add_argument(
        "--btrfs-mirror",
        action="store_true",
        help=f"fio on the btrfs RAID1 mounted at {BTRFS_MNT} (SKIP if none)",
    )
    ap.add_argument(
        "--btrfs-mnt",
        default=BTRFS_MNT,
        help="with --btrfs-mirror: mounted btrfs to bench (e.g. /srv/single)",
    )
    ap.add_argument(
        "--btrfs-config",
        action="append",
        metavar="CSUM[:MOUNTOPTS]",
        help="WIPES --btrfs-serials, mkfs.btrfs raid1 --csum CSUM (crc32c|xxhash|sha256|"
        "blake2b), mounts with MOUNTOPTS, then runs --btrfs-mirror; repeatable",
    )
    ap.add_argument(
        "--btrfs-serials",
        nargs=2,
        metavar="SERIAL",
        help="the two WD82PURZ serials --btrfs-config wipes (by-id; sdX never used)",
    )
    ap.add_argument(
        "--btrfs-raw",
        action="append",
        metavar="SERIAL",
        help="single-disk fio on the raw disk with this serial (WRITES to it)",
    )
    ap.add_argument(
        "--btrfs-crypt",
        default="",
        metavar="CIPHER",
        help="with --btrfs-config: dm-crypt under each disk, e.g. capi:xts(aes)-plain64",
    )
    ap.add_argument(
        "--btrfs-data",
        choices=("incompressible", "compressible"),
        default="incompressible",
    )
    ap.add_argument(
        "--btrfs-buffered",
        action="store_true",
        help="fio direct=0 (needed for compression: btrfs O_DIRECT is never compressed)",
    )
    ap.add_argument("--btrfs-runtime", type=int, default=BTRFS_RUNTIME_S)
    ap.add_argument(
        "--i-accept-wipe",
        action="store_true",
        help="required with --btrfs-config / --btrfs-raw: destroys the named disks",
    )
    ap.add_argument(
        "--btrfs-readspread",
        action="store_true",
        help="1/2/4 parallel readers on the mirror + per-disk MB/s (#372)",
    )
    ap.add_argument(
        "--net-ceiling",
        action="store_true",
        help="iperf3 box 10G <-> this host, both directions (#372)",
    )
    ap.add_argument(
        "--smb",
        action="store_true",
        help="fio + small files over cifs 3.1.1 to the Fedora Samba shares (#372)",
    )
    ap.add_argument(
        "--nfs",
        action="store_true",
        help="fio + small files over NFSv4.2 to the Fedora exports (#372)",
    )
    ap.add_argument(
        "--share-targets",
        nargs="+",
        default=["mirror", "single", "system"],
        choices=sorted(SHARES_TARGETS),
        help="with --smb/--nfs (system is NFS only)",
    )
    ap.add_argument(
        "--shares-size", default=SHARES_SEQ_SIZE, help="seq file size for --smb/--nfs"
    )
    ap.add_argument(
        "--hash",
        action="store_true",
        help="AF_ALG throughput of crc32c/xxhash64/sha256/blake2b-256 per driver",
    )
    ap.add_argument(
        "--crypt-impls",
        action="store_true",
        help="dm-crypt aes-xts per kernel driver on a zram device (no disk)",
    )
    ap.add_argument(
        "--crypt-stats",
        action="store_true",
        help="with --crypt-impls: time al_ssm's submit/lock/spin sections (stats=1, ~4%% CPU)",
    )
    ap.add_argument(
        "--crypt-perf",
        action="store_true",
        help="perf record -a of dm-crypt on zram (al_ssm 512 B / 4 KiB, CE): top symbols into the snapshot",
    )
    ap.add_argument(
        "--usb-fio-write",
        action="store_true",
        help="with --usb-fio: also write jobs, only onto the allow-listed USB SSD",
    )
    ap.add_argument(
        "--dma-iterations",
        type=int,
        default=20000,
        help="dmatest iterations per thread",
    )
    ap.add_argument(
        "--dma-reload",
        action="store_true",
        help="also rmmod/modprobe al_dma and run again (#289/#23); can wedge the engine",
    )
    ap.add_argument(
        "--dma-pq",
        action="store_true",
        help="with --dma-reload: reload with enable_pq=1 (the default) and run PQ at 8/16 KiB (#169)",
    )
    ap.add_argument("--i-accept-a-reboot", action="store_true")
    ap.add_argument(
        "--ssm",
        action="store_true",
        help="also drive al_ssm through dm-crypt: integrity + quiesce (#267, #300)",
    )
    ap.add_argument(
        "--md",
        action="store_true",
        help="md RAID5/6 on loop devices over tmpfs: async_tx XOR/PQ via al_dma (#319)",
    )
    ap.add_argument("--ssm-writers", type=int, default=4)
    ap.add_argument("--ssm-mib", type=int, default=64)
    ap.add_argument(
        "--ssm-unbind-under-load",
        action="store_true",
        help="with --ssm: PCI-unbind al_ssm while writers run (#301); needs --i-accept-a-crash",
    )
    ap.add_argument("--i-accept-a-crash", action="store_true")
    ap.add_argument(
        "--stress",
        action="store_true",
        help="also run memtester + stress-ng on the box (heavy; not for --idle)",
    )
    ap.add_argument("--stress-secs", type=int, default=60)
    ap.add_argument(
        "--eth-duration", type=int, default=8, help="seconds per direction per port"
    )
    ap.add_argument(
        "--crypto-mb", type=int, default=32, help="MB encrypted per crypto driver"
    )
    ap.add_argument(
        "--out",
        type=Path,
        help="write JSON snapshot here (default: bench-history/bench-<timestamp>.json, "
        "git-tracked - commit it after the run)",
    )
    ap.add_argument(
        "--baseline",
        type=Path,
        default=BASELINE,
        help="known-good metrics --idle compares against (default: %(default)s)",
    )
    ap.add_argument(
        "--save-baseline",
        action="store_true",
        help="after an all-green run, write its metrics to --baseline",
    )
    ap.add_argument(
        "--idle",
        action="store_true",
        help="loop while the box is otherwise unused; print findings only "
        "(failures, regressions vs --baseline); everything goes to the log",
    )
    ap.add_argument(
        "--idle-gap", type=int, default=IDLE_GAP_S, help="seconds between cycles"
    )
    ap.add_argument(
        "--idle-retry",
        type=int,
        default=IDLE_RETRY_S,
        help="seconds between probes while busy",
    )
    ap.add_argument(
        "--idle-cycles",
        type=int,
        default=0,
        help="stop after N cycles (0 = until Ctrl-C)",
    )
    ap.add_argument(
        "--idle-allow-sessions",
        action="store_true",
        help="do not treat a recently active login on the box as busy",
    )
    ap.add_argument(
        "--compare",
        nargs=2,
        metavar=("BEFORE.json", "AFTER.json"),
        help="skip running, just diff two prior snapshots",
    )
    args = ap.parse_args()
    if (args.dma_reload or args.dma_pq) and not args.i_accept_a_reboot:
        sys.exit(
            "--dma-reload/--dma-pq can wedge the engine (#23): add --i-accept-a-reboot"
        )
    if args.ssm_unbind_under_load and not (args.ssm and args.i_accept_a_crash):
        sys.exit(
            "--ssm-unbind-under-load can crash the box: needs --ssm --i-accept-a-crash"
        )
    if args.ssm and (args.ssm_mib * 256) % args.ssm_writers:
        sys.exit("--ssm-mib must split into whole 4 KiB blocks per --ssm-writers")
    if args.dma_pq and not args.dma_reload:
        sys.exit("--dma-pq needs --dma-reload (enable_pq is a module parameter)")
    if args.btrfs_config and not (args.btrfs_serials and args.i_accept_wipe):
        sys.exit(
            "--btrfs-config wipes disks: needs --btrfs-serials A B --i-accept-wipe"
        )
    if args.btrfs_raw and not args.i_accept_wipe:
        sys.exit("--btrfs-raw writes to the disk: needs --i-accept-wipe")
    if args.usb_fio_write and not args.usb_fio:
        sys.exit("--usb-fio-write needs --usb-fio")
    if args.idle and (args.pool_fio or args.pool_nfs or args.pool_crypt):
        sys.exit(
            "--pool-fio/--pool-nfs/--pool-crypt are not for --idle (heavy load, creates datasets)"
        )
    if args.idle and (
        args.btrfs_mirror
        or args.btrfs_readspread
        or args.net_ceiling
        or args.smb
        or args.nfs
        or args.btrfs_config
        or args.btrfs_raw
        or args.hash
        or args.crypt_impls
        or args.crypt_perf
    ):
        sys.exit("--btrfs-*/--hash/--crypt-impls are not for --idle")
    if args.idle and args.usb_fio:
        sys.exit("--usb-fio is not for --idle (fio load; not unattended)")
    if args.idle:
        heavy = [
            f
            for f in ("ssm", "md", "stress", "dma_reload", "dma_pq", "save_baseline")
            if getattr(args, f)
        ]
        if heavy or args.out:
            sys.exit(
                "--idle is unattended: no --ssm/--stress/--dma-reload/--dma-pq "
                "(they can wedge the box), no --save-baseline/--out"
            )
        return run_idle(args)

    if args.compare:
        return do_compare(Path(args.compare[0]), Path(args.compare[1]))

    result = run_suite(args)

    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(f"\n=== {result['timestamp']} ({result['commit']}) ===\n")
        for c in result["checks"]:
            f.write(f"[{'PASS' if c['ok'] else 'FAIL'}] {c['name']}: {c['detail']}\n")

    out_path = args.out or Path(
        f"bench-history/bench-{datetime.datetime.now().astimezone().strftime('%Y%m%d-%H%M%S')}.json"
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(result, indent=2))
    print(f"\nsnapshot written to {out_path}")
    if args.save_baseline:
        if result["all_ok"]:
            keep = {
                k: result[k]
                for k in ("timestamp", "kernel", "commit", "host", "metrics")
            }
            args.baseline.parent.mkdir(parents=True, exist_ok=True)
            args.baseline.write_text(json.dumps(keep, indent=2) + "\n")
            print(f"baseline written to {args.baseline}")
        else:
            print("not saving a baseline: some checks failed")

    print("\nALL CHECKS PASSED" if result["all_ok"] else "\nSOME CHECKS FAILED")
    return 0 if result["all_ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
