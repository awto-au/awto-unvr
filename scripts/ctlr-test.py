#!/usr/bin/env python3
"""Stage a breadcrumb kernel variant in the unifi slot and boot it once at CPU_MHZ; print the verdict.

usage: ctlr-test.py VARIANT CPU_MHZ [IDLE=wfisettle]    VARIANT = A|B|C|<uImage path>. Log: tmp/logs/ctlr-test.log
Verdict: 'login'/'Kernel panic'/'Oops'/hang, from the console log after Starting kernel.
"""

import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOG = REPO / "tmp/logs/unvr-console.log"
IMG = REPO / "tmp/refs/build-out-fedora-breadcrumb"
ARGS = (
    "console=ttyS0,115200 rootfstype=ext4 rw rootwait selinux=0 reboot=cold pci=pcie_bus_perf "
    "root=PARTUUID=1b2668e6-4506-4629-9bd0-f6f5c22f1e59 awto.profile=unifi idle={idle} panic=3 "
    "earlycon=uart8250,mmio32,0xfd883000 ignore_loglevel"
)
RUN_S = 75  # U-Boot ~25 s + kernel boot to login ~25 s + margin; a crash shows <1 s after Starting kernel


def dev(*a, **k):
    return subprocess.run(
        [sys.executable, str(REPO / "dev.py"), *a],
        check=False,
        capture_output=True,
        text=True,
        **k,
    )


def main() -> int:
    v, mhz = sys.argv[1], sys.argv[2]
    idle = sys.argv[3] if len(sys.argv) > 3 else "wfisettle"
    img = Path(v) if "/" in v else IMG / f"uImage-unvr-ea16-ctlr{v}"
    for _ in range(40):
        if dev("ssh", "--", "true").returncode == 0:
            break
        time.sleep(4)
    dev(
        "boot-next", "stage", "unifi", "--uimage", str(img), "--dtb", "tmp/bc/unvr.dtb",
        "--initrd", "tmp/bc/initrd", "--bootargs", ARGS.format(idle=idle),
    )  # fmt: skip
    dev("boot-next", "unifi")
    dev("boot-next", "cpu", mhz, "--l2", "3,3")
    mark = len(LOG.read_bytes().splitlines())
    dev("ssh", "--", "systemctl reboot")
    t0 = time.time()
    txt = ""
    while time.time() - t0 < RUN_S:
        time.sleep(3)
        txt = b"\n".join(LOG.read_bytes().splitlines()[mark:]).decode("latin1")
        if "login:" in txt or "Oops" in txt:
            break
    i = txt.find("Starting kernel")
    body = txt[i:] if i >= 0 else txt
    verdict = (
        "LOGIN" if "login:" in body else "OOPS" if "Oops" in body else "HANG/RESET"
    )
    (REPO / "tmp/logs/ctlr-test.log").write_text(body)
    last = [ln for ln in body.splitlines() if "] [" in ln][-1:] or [""]
    print(f"{v} {mhz} MHz idle={idle}: {verdict}; last: {last[0][:120]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
