#!/usr/bin/env python3
"""Bounded UDP flood to a discard port, for ifdown-under-load tests (al-eth-flap-test.py, #335).

Duration is a hard cap: set it to cover the test (flap loop ~0.25 s x N).
"""

import argparse
import socket
import time

ap = argparse.ArgumentParser()
ap.add_argument("dst")
ap.add_argument("--src", required=True, help="host address on the NIC facing the box")
ap.add_argument("--secs", type=float, required=True)
a = ap.parse_args()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind((a.src, 0))
buf = b"x" * 1400
n = 0
end = time.monotonic() + a.secs
while time.monotonic() < end:
    s.sendto(buf, (a.dst, 9))
    n += 1
print(f"sent {n} packets")
