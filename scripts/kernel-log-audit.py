#!/usr/bin/env python3
"""Count kernel error/warning signatures in console logs (#414).

Usage: kernel-log-audit.py [FILE ...]   (default: tmp/logs/unvr-console.log*)
Out: table to stdout + tmp/logs/kernel-log-audit.log
"""

import collections
import glob
import os
import re
import sys

REPO = os.environ.get("UNVR_REPO") or os.path.dirname(
    os.path.dirname(os.path.abspath(__file__))
)
LOG = os.path.join(REPO, "tmp", "logs", "kernel-log-audit.log")

PATTERNS = {
    "panic": r"Kernel panic - not syncing",
    "panic-fatal-irq": r"Fatal exception in interrupt",
    "oops": r"Internal error: Oops",
    "warning": r"WARNING: ",
    "bug": r"\bBUG: ",
    "kasan": r"BUG: KASAN",
    "lockdep": r"possible (circular|recursive) locking|inconsistent lock state|lock held",
    "nobody-cared": r"nobody cared",
    "irq-disabled": r"Disabling IRQ #",
    "spurious": r"[Ss]purious",
    "unhandled-irq": r"[Uu]nhandled (irq|interrupt|fault)",
    "serror": r"SError",
    "edac": r"EDAC",
    "rcu-stall": r"rcu.*(stall|detected)",
    "softlockup": r"soft lockup",
    "hung-task": r"blocked for more than",
    "al_eth-vector-masked": r"vector masked with no poll",
    "al_eth-tx-timeout": r"NETDEV WATCHDOG|transmit queue .* timed out",
    "ata-error": r"ata\d+(\.\d+)?: .*(error|exception|failed)",
    "usb-error": r"usb .*(error|reset|disconnect)",
    "mmc/nand-error": r"(nand|mtd).*(error|fail)",
    "call-trace": r"Call trace:",
    "irq-error-generic": r"irq .*(error|fail)",
}


def main():
    files = sys.argv[1:] or sorted(
        glob.glob(os.path.join(REPO, "tmp/logs/unvr-console.log*"))
    )
    counts = collections.Counter()
    first = {}
    rx = {k: re.compile(v) for k, v in PATTERNS.items()}
    for f in files:
        with open(f, errors="replace") as fh:
            for i, line in enumerate(fh, 1):
                for k, r in rx.items():
                    if r.search(line):
                        counts[k] += 1
                        first.setdefault(
                            k, f"{os.path.basename(f)}:{i}: {line.strip()[:140]}"
                        )
    out = [f"files: {', '.join(os.path.basename(f) for f in files)}"]
    for k in PATTERNS:
        out.append(f"{counts[k]:6d}  {k:22s} {first.get(k, '')}")
    text = "\n".join(out)
    print(text)
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh:
        fh.write(text + "\n")


if __name__ == "__main__":
    main()
