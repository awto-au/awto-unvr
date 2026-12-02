#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Write awto-uboot into NAND from running Linux on woomera (no serial console needed).

  ./dev.py flash-uboot-linux                 # plan + checks only
  ./dev.py flash-uboot-linux --go            # back up, erase, write, verify

- Target = the mtd partition LABELLED awto-uboot, must be 1 MiB with 256 KiB erase blocks; refuses otherwise.
- Refuses unless: CPU PLL at the strap 1700 MHz (#29: NAND writes failed at 2000), the image has a U-Boot banner,
  fits the partition, and no erase block in the partition is bad.
- Backs up the current partition (box /root and tmp/flash-uboot-linux/) before erasing.
- Verify: read back == image (rest 0xff), then nand-survey.py ecc: BCH parity matches the independent model.
- A stock-U-Boot read problem cannot be seen from here: recovery = serial console (<Esc><Esc> at stock, netboot).
"""

from __future__ import annotations

import hashlib
import subprocess
import sys
import time
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from _net import WOOMERA_DATA_IP  # noqa: E402
from _repo import REPO, make_log  # noqa: E402

log = make_log("flash-uboot-linux")
IMAGE = REPO / "tmp" / "uboot-build" / "u-boot.bin"
LABEL = "awto-uboot"
PART_SIZE, ERASE = 0x100000, 0x40000
PAGE = 4096
BOX = f"root@{WOOMERA_DATA_IP}"
OUT = REPO / "tmp" / "flash-uboot-linux"
PATHX = "export PATH=/usr/sbin:$PATH; set -o pipefail; "
# 1 MiB erase+write on this NAND: 4 x tBERS 10 ms + 256 x tPROG 600 us ~ 0.2 s; ssh + nanddump ~ 5 s. 60 s = stall bound.
SSH_TIMEOUT_S = 60


def box(cmd: str, timeout: int = SSH_TIMEOUT_S) -> str:
    r = subprocess.run(
        ["ssh", BOX, PATHX + cmd], capture_output=True, text=True, timeout=timeout
    )
    out = (r.stdout + r.stderr).strip()
    if r.returncode:
        raise SystemExit(f"FAIL (rc {r.returncode}): {cmd}\n{out}")
    return out


def find_mtd() -> str:
    for line in box("cat /proc/mtd").splitlines()[1:]:
        dev, size, erase, name = line.split(maxsplit=3)
        if name.strip('"') == LABEL:
            if int(size, 16) != PART_SIZE or int(erase, 16) != ERASE:
                raise SystemExit(
                    f"refused: {dev} size 0x{size} erase 0x{erase} not 1 MiB / 256 KiB"
                )
            return "/dev/" + dev.rstrip(":")
    raise SystemExit(f"refused: no mtd labelled {LABEL}")


def first_unwritten_page(mtd: str, img: bytes) -> int:
    """First page whose NAND content is not yet the image; refuses if it is neither image nor blank."""
    box(f"nanddump -q -l {PART_SIZE} -f /root/u-boot-progress.bin {mtd}")
    subprocess.run(
        ["scp", "-q", f"{BOX}:/root/u-boot-progress.bin", str(OUT / "progress.bin")],
        check=True,
        timeout=SSH_TIMEOUT_S,
    )
    cur = (OUT / "progress.bin").read_bytes()
    for p in range((len(img) + PAGE - 1) // PAGE):
        want = img[p * PAGE : (p + 1) * PAGE]
        got = cur[p * PAGE : p * PAGE + len(want)]
        if got == want:
            continue
        if got != b"\xff" * len(got):
            raise SystemExit(f"page {p} is neither the image nor blank: erase needed")
        return p
    return -1


# al_nand times out a page now and then (#320: 'command FIFO still busy after 64 us') with the page left blank.
# Blank pages after the last good one can be programmed in order without an erase, so resume there.
WRITE_TRIES = 20


def write_resuming(mtd: str, img: bytes) -> None:
    for attempt in range(1, WRITE_TRIES + 1):
        p = first_unwritten_page(mtd, img)
        if p < 0:
            log(f"write complete after {attempt - 1} nandwrite run(s)")
            return
        off = p * PAGE
        log(f"nandwrite run {attempt}: from page {p} (offset 0x{off:x})")
        r = subprocess.run(
            [
                "ssh",
                BOX,
                PATHX
                + f"tail -c +{off + 1} /root/u-boot-new.bin > /root/u-boot-part.bin && "
                f"nandwrite -p -s {off} {mtd} /root/u-boot-part.bin 2>&1 | tail -1",
            ],
            capture_output=True,
            text=True,
            timeout=SSH_TIMEOUT_S,
        )
        log(f"  rc={r.returncode} {(r.stdout + r.stderr).strip()[-120:]}")
    raise SystemExit(f"write did not complete in {WRITE_TRIES} runs: do not reboot")


def main() -> int:
    go = "--go" in sys.argv
    img = IMAGE.read_bytes()
    crc = zlib.crc32(img)
    banner = next((s for s in img.split(b"\0") if s.startswith(b"U-Boot 20")), b"")
    log(
        f"image {IMAGE}: {len(img)} B, CRC32 0x{crc:08x}, banner {banner.decode(errors='replace')!r}"
    )
    if not banner or len(img) > PART_SIZE:
        raise SystemExit("refused: no U-Boot banner or image larger than the partition")
    s0 = box(
        "python3 -c \"import mmap,os,struct;f=os.open('/dev/mem',os.O_RDONLY|os.O_SYNC);"
        "m=mmap.mmap(f,4096,mmap.MAP_SHARED,mmap.PROT_READ,offset=0xfd860000);"
        "print(hex(struct.unpack('<I',m[0xd00:0xd04])[0]&0x7fffffff))\""
    )
    if s0 != "0x1000021":
        raise SystemExit(
            f"refused: CPU PLL setup_0 {s0}, not the 1700 MHz strap value (./dev.py cpu-pll set 1700 --go)"
        )
    mtd = find_mtd()
    rep = box(f"nanddump --bb=dumpbad -l {PART_SIZE} -f /dev/null {mtd} 2>&1")
    bad = next(
        (
            ln.split(":")[1].strip()
            for ln in rep.splitlines()
            if ln.startswith("Number of bad blocks:")
        ),
        "?",
    )
    log(f"target {mtd} ({LABEL}); bad blocks: {bad}; CPU at 1700 MHz")
    if bad != "0":
        raise SystemExit("refused: bad block reported in the target partition")
    if not go:
        log("plan only: pass --go to back up, erase, write and verify")
        return 0
    OUT.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    bk = f"/root/awto-uboot-mtd-before-{stamp}.bin"
    box(f"nanddump -q -l {PART_SIZE} -f {bk} {mtd}")
    subprocess.run(
        ["scp", "-q", f"{BOX}:{bk}", str(OUT / Path(bk).name)],
        check=True,
        timeout=SSH_TIMEOUT_S,
    )
    log(f"backup: {bk} and {OUT / Path(bk).name}")
    subprocess.run(
        ["scp", "-q", str(IMAGE), f"{BOX}:/root/u-boot-new.bin"],
        check=True,
        timeout=SSH_TIMEOUT_S,
    )
    if (
        box("sha256sum /root/u-boot-new.bin").split()[0]
        != hashlib.sha256(img).hexdigest()
    ):
        raise SystemExit("refused: image changed in transit")
    if "--redo-block0" in sys.argv:
        # first-run pages carried a non-0xff OOB tail; stock-written pages do not (#275)
        log(box(f"flash_erase {mtd} 0 1 2>&1 | tail -1"))
    elif "--resume" not in sys.argv:
        log(box(f"flash_erase {mtd} 0 0 2>&1 | tail -1"))
    write_resuming(mtd, img)
    box(f"nanddump -q -l {PART_SIZE} -f /root/u-boot-readback.bin {mtd}")
    subprocess.run(
        ["scp", "-q", f"{BOX}:/root/u-boot-readback.bin", str(OUT / "readback.bin")],
        check=True,
        timeout=SSH_TIMEOUT_S,
    )
    rb = (OUT / "readback.bin").read_bytes()
    ok_img = rb[: len(img)] == img
    ok_pad = rb[len(img) :] == b"\xff" * (PART_SIZE - len(img))
    log(f"readback: image bytes match {ok_img}, tail all 0xff {ok_pad}")
    pages = (len(img) + PAGE - 1) // PAGE
    ecc = subprocess.run(
        [
            sys.executable,
            str(HERE / "nand-survey.py"),
            "ecc",
            "--label",
            LABEL,
            "--pages",
            str(pages),
        ],
        capture_output=True,
        text=True,
        timeout=300,  # BCH model over ~210 pages in Python: well under a minute
        env={"AWTO_ALLOW_DIRECT_SCRIPT": "1", **__import__("os").environ},
    )
    eccout = (ecc.stdout + ecc.stderr).strip().splitlines()
    log("ecc: " + (eccout[-1] if eccout else "(no output)"))
    if not (ok_img and ok_pad) or ecc.returncode:
        log(
            "VERIFY FAILED: do not reboot; rewrite the backup with nandwrite -p, or fix and retry"
        )
        return 1
    log("VERIFY OK: written image reads back exactly and its ECC matches the model")
    return 0


if __name__ == "__main__":
    sys.exit(main())
