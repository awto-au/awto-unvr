# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""unifi-return-to-fedora.py prep on a fake rootfs (#383): content + idempotence."""

from __future__ import annotations

import importlib.util
import os
import shutil
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))
import _box  # noqa: E402
import _net  # noqa: E402

SCRIPT = (
    Path(__file__).resolve().parent.parent / "scripts" / "unifi-return-to-fedora.py"
)
pytestmark = pytest.mark.skipif(
    shutil.which("ssh-keygen") is None, reason="needs ssh-keygen"
)


def load():
    spec = importlib.util.spec_from_file_location("unifi_return", SCRIPT)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def snapshot(root: Path) -> dict[str, tuple]:
    out = {}
    for p in sorted(root.rglob("*")):
        if p.is_symlink():
            out[str(p)] = ("L", os.readlink(p))
        elif p.is_file():
            out[str(p)] = ("F", p.read_bytes(), p.stat().st_mode)
    return out


def test_prep_idempotent(tmp_path):
    root = tmp_path / "root"
    (root / "sbin").mkdir(parents=True)
    (root / "sbin" / "init").write_text("")
    (root / "etc/systemd/system").mkdir(parents=True)
    sysd = root / "lib/systemd/system"
    sysd.mkdir(parents=True)
    for u in ("ssh.service", "systemd-networkd.service"):
        (sysd / u).write_text("")
    key = tmp_path / "k.pub"
    key.write_text("ssh-ed25519 AAAA test\n")
    m = load()
    assert m.prep(str(root), None, str(key)) == 0
    net = (root / m.NET_FILE).read_text()
    assert net.startswith(f"[Match]\nMACAddress={_box.MAC_10G}\n")
    assert f"Address={_net.WOOMERA_DATA_IP}/24" in net
    assert (root / m.MODLOAD_FILE).read_text().splitlines() == [
        "mtd",
        "ofpart",
        "spi_nor",
        "mtdblock",
    ]
    assert (root / "root/.ssh/authorized_keys").read_text() == "ssh-ed25519 AAAA test\n"
    assert (
        root / "etc/systemd/system/multi-user.target.wants/ssh.service"
    ).is_symlink()
    assert list((root / "etc/ssh").glob("ssh_host_*_key"))
    assert (root / "etc/systemd/system/awto-return-to-fedora.service").exists()
    first = snapshot(root)
    assert m.prep(str(root), None, str(key)) == 0
    assert snapshot(root) == first


def test_prep_refuses_non_rootfs(tmp_path):
    assert load().prep(str(tmp_path), None, str(tmp_path / "x")) == 1
