#!/usr/bin/env python3
"""Flash awto-uboot into NAND and point stock U-Boot's bootcmd at it (#216).

Makes awto-uboot the default boot stage instead of stock loading a kernel
directly. awto-uboot then boots the kernel from the SSD (its own compiled
CONFIG_BOOTCOMMAND scans scsi for /boot/uImage), which is ~6x faster than
NAND (148 ms vs 1580 ms for the same 19 MB) and puts OUR bootargs in charge -
so console=ttyS0,1500000 (#220) actually takes effect. Stock's compiled
bootargs say 115200 and cannot be changed; they win on the direct-NAND path.

Layout (NAND offsets):
  awto-uboot @ 0x1300000  (start of the unused rootfs partition, 2 MiB span)
  stock kernel @ 0x300000 is left intact, but is NOT a recovery path: that
  image is not genuine stock firmware and does not boot (#166). Recovery is
  netboot from stock, which needs working 1G.

Stock loads it as a RAW image at awto-uboot's link address (CONFIG_TEXT_BASE
0x01100000) and jumps with `go`, not bootm: u-boot.bin has no uImage header.

Recovery if this goes wrong: interrupt stock with <Esc><Esc>, then NETBOOT.
`run bootnand` is NOT a recovery path - the NAND image at 0x300000 is not
genuine stock firmware and does not boot (#166). Needs working 1G.
"""

from __future__ import annotations

import os
import re
import sys
import time
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "scripts"))
os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")
from _firewall import ensure_tftp_open  # noqa: E402

import _console  # noqa: E402
from _console import STOCK_PROMPT  # noqa: E402
from _net import UNVR_IPADDR as IPADDR  # noqa: E402
from _net import detect_server_ip  # noqa: E402
from _repo import make_log  # noqa: E402

# tmp/tftp, matching dev.py's TFTP_ROOT and what the running tftpd serves.
# images/tftp is the deploy-artifact dir and is NOT the server root (#dev.py:1012).
TFTP_DIR = REPO / "tmp/tftp"

SOCK = _console.SOCK

UBOOT_BIN = REPO / "tmp/uboot-build/u-boot.bin"
TFTP_NAME = "u-boot-awto.bin"

# awto-uboot's link address (CONFIG_TEXT_BASE in alpine_v2_unvr_defconfig).
# It must be loaded at, and entered at, exactly this address.
TEXT_BASE = "0x01100000"
# Staging address for tftp/nand-read. Well clear of TEXT_BASE so the copy
# never overlaps the region it is about to run from.
STAGE = "0x02000000"

U_NAND = "0x1300000"
# 2 MiB = the awto-uboot partition (#402): packed u-boot.bin is ~1.28 MB. NAND erase/write
# must be block-aligned (0x40000); keep equal to PART_SIZE in flash-uboot-linux.py.
U_SPAN = "0x200000"

# Stock's bootcmd: pull awto-uboot out of NAND and enter it. `go` because
# u-boot.bin is a raw image with no uImage header for bootm to parse.
BOOTCMD = f"nand read {TEXT_BASE} {U_NAND} {U_SPAN}; go {TEXT_BASE}"


log = make_log("flash-awto-uboot")


def step(s, cmd, needle, limit, label):
    s.sendall(cmd.encode() + b"\n")
    buf = b""
    end = time.monotonic() + limit
    while time.monotonic() < end:
        try:
            c = s.recv(4096)
        except TimeoutError:
            continue
        if not c:
            break
        buf += c
        if needle.encode() in buf:
            log(f"  OK: {label}")
            return buf
    log(
        f"  FAIL: {label} — did not see {needle!r} in {limit}s\n{buf.decode(errors='replace')[-400:]}"
    )
    raise SystemExit(3)


def set_bootcmd_only():
    """Stock env only: bootcmd reads U_SPAN. Harmless with an older, smaller image (#402)."""
    if not SOCK.exists():
        sys.exit(f"console socket absent: {SOCK}")
    s = _console.connect(timeout=0.1)
    step(s, "", STOCK_PROMPT, 5, "at stock U-Boot prompt")
    step(s, f"setenv bootcmd '{BOOTCMD}'", STOCK_PROMPT, 5, "set bootcmd")
    step(s, "saveenv", "done", 15, "saveenv")
    log(f"stock bootcmd now: {BOOTCMD}")
    s.close()
    return 0


def main():
    if "--bootcmd-only" in sys.argv:
        return set_bootcmd_only()
    if not UBOOT_BIN.exists():
        sys.exit(f"no awto-uboot binary: {UBOOT_BIN} (run ./dev.py build-uboot)")
    size = UBOOT_BIN.stat().st_size
    if size > int(U_SPAN, 16):
        sys.exit(f"u-boot.bin is {size} B, larger than the {U_SPAN} NAND span")
    log(f"awto-uboot: {UBOOT_BIN} ({size} B), link/entry {TEXT_BASE}")

    staged = TFTP_DIR / TFTP_NAME
    staged.write_bytes(UBOOT_BIN.read_bytes())
    log(f"staged for tftp: {staged}")

    if not SOCK.exists():
        sys.exit(f"console socket absent: {SOCK}")
    server_ip = detect_server_ip()
    log(f"tftp server IP (auto-detected): {server_ip}")
    ensure_tftp_open(server_ip=server_ip, log=log)

    s = _console.connect(timeout=0.1)

    step(s, "", STOCK_PROMPT, 5, "at stock U-Boot prompt")
    log("=== flashing awto-uboot to NAND (stock kernel @0x300000 preserved) ===")
    step(s, f"setenv ipaddr {IPADDR}", STOCK_PROMPT, 5, "set ipaddr")
    step(s, f"setenv serverip {server_ip}", STOCK_PROMPT, 5, "set serverip")
    # Needle is the line's end ("... = N (hex hex)") so the count is complete.
    out = step(s, f"tftpboot {STAGE} {TFTP_NAME}", "hex)", 60, f"tftp {TFTP_NAME}")
    # Size check BEFORE erasing NAND: a stale file of the same name from
    # another tftpd root once got flashed and was only caught by the CRC.
    size_want = UBOOT_BIN.stat().st_size
    m = re.search(r"Bytes transferred = (\d+)", (out or b"").decode(errors="replace"))
    if not m or int(m.group(1)) != size_want:
        sys.exit(
            f"ABORT before erase: tftp delivered {m.group(1) if m else '?'} bytes, "
            f"built {size_want} - wrong file served (check the tftpd root)"
        )
    log(f"  OK: tftp size {size_want} matches the build")
    step(s, f"nand erase {U_NAND} {U_SPAN}", "OK", 30, "erase awto-uboot region")
    step(s, f"nand write {STAGE} {U_NAND} {U_SPAN}", "OK", 60, "write awto-uboot")

    # Read back and CRC-VERIFY before committing bootcmd: a bad write that
    # only surfaces at the next cold boot leaves the box in stock with no
    # kernel path. crc32 is present in this 2015.07 build (used by the UEFI
    # chainload path), so compare the readback against the staged image
    # rather than only proving the read returned OK.
    step(s, f"nand read {TEXT_BASE} {U_NAND} {U_SPAN}", "OK", 30, "read back")
    want = zlib.crc32(UBOOT_BIN.read_bytes()) & 0xFFFFFFFF
    size = UBOOT_BIN.stat().st_size
    step(
        s,
        f"crc32 {TEXT_BASE} 0x{size:x}",
        f"{want:08x}",
        20,
        f"verify readback crc32 == {want:08x}",
    )

    step(s, f"setenv bootcmd '{BOOTCMD}'", STOCK_PROMPT, 5, "set bootcmd")
    step(s, "saveenv", "done", 15, "saveenv")
    log("DONE — awto-uboot in NAND, stock bootcmd chainloads it. Reset to verify.")
    log("If it fails to come up: <Esc><Esc> at stock, then NETBOOT (needs 1G).")
    log(
        "NOT `run bootnand` - that image is not genuine stock and does not boot (#166)."
    )
    log("")
    log("NEXT, and it is REQUIRED: awto-uboot has a saved env in mtd3 pinning")
    log("baudrate=115200, and a saved env beats compiled CONFIG_BAUDRATE. At the")
    log("awto-nas# prompt run:  env default -a; saveenv")
    log("Then the console is 1500000 from awto-uboot's banner onward - reattach")
    log("with UNVR_CONSOLE_BAUD=1500000. Until then it stays 115200 (#220).")
    s.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
