#!/usr/bin/env python3
"""Interrupt accounting on woomera (#414): who requests, who fires, who is unclaimed.

Usage: irq-audit.py            # runs the collector on the box over ssh
       irq-audit.py --remote   # (internal) collector, prints JSON
Out: stdout + tmp/logs/414-irq-audit.log
Reports:
  - DT nodes with `interrupts` (status okay) and no bound driver
  - requested IRQs with a zero count on every CPU
  - per-CPU totals and IPI/timer counts (CPU2 vs rest)
  - GIC/IRQ error and spurious counters, EDAC counts, cpuidle states, cpuinfo
"""

import glob
import json
import os
import re
import subprocess
import sys

REPO = os.environ.get("UNVR_REPO") or os.path.dirname(
    os.path.dirname(os.path.abspath(__file__))
)
LOG = os.path.join(REPO, "tmp", "logs", "414-irq-audit.log")


def rd(p):
    try:
        with open(p, errors="replace") as f:
            return f.read()
    except OSError:
        return None


def be32s(b):
    return [int.from_bytes(b[i : i + 4], "big") for i in range(0, len(b) - 3, 4)]


def remote():
    out = {}
    out["interrupts"] = rd("/proc/interrupts")
    out["softirqs"] = rd("/proc/softirqs")
    out["cpuinfo"] = rd("/proc/cpuinfo")
    out["cmdline"] = rd("/proc/cmdline")
    out["uname"] = os.uname().release
    out["uptime"] = rd("/proc/uptime")
    out["cpuidle"] = {}
    for st in sorted(glob.glob("/sys/devices/system/cpu/cpu*/cpuidle/state*")):
        out["cpuidle"][st.split("devices/system/cpu/")[1]] = {
            k: (rd(f"{st}/{k}") or "").strip()
            for k in ("name", "usage", "time", "disable", "latency", "residency")
        }
    out["cpuidle_driver"] = (
        rd("/sys/devices/system/cpu/cpuidle/current_driver") or ""
    ).strip()
    out["cpuidle_gov"] = (
        rd("/sys/devices/system/cpu/cpuidle/current_governor") or ""
    ).strip()
    out["edac"] = {
        p.split("edac/")[1]: (rd(p) or "").strip()
        for p in glob.glob("/sys/devices/system/edac/mc/mc*/*_count")
    }
    # IRQ debugfs
    irqs = {}
    for p in glob.glob("/sys/kernel/debug/irq/irqs/*"):
        irqs[os.path.basename(p)] = rd(p)
    out["irq_debugfs"] = irqs
    out["domains"] = {
        os.path.basename(p): rd(p) for p in glob.glob("/sys/kernel/debug/irq/domains/*")
    }
    # irq affinity / spurious counters
    aff = {}
    for d in glob.glob("/proc/irq/*"):
        n = os.path.basename(d)
        if n.isdigit():
            aff[n] = {
                "affinity": (rd(f"{d}/smp_affinity_list") or "").strip(),
                "effective": (rd(f"{d}/effective_affinity_list") or "").strip(),
                "spurious": (rd(f"{d}/spurious") or "").strip(),
                "actions": os.listdir(d),
            }
    out["proc_irq"] = aff
    # DT nodes with interrupts + bound driver
    base = "/sys/firmware/devicetree/base"
    bound = {}
    for bus in ("platform", "amba", "pci"):
        for dev in glob.glob(f"/sys/bus/{bus}/devices/*"):
            of = (
                os.path.realpath(f"{dev}/of_node")
                if os.path.exists(f"{dev}/of_node")
                else None
            )
            drv = (
                os.path.basename(os.path.realpath(f"{dev}/driver"))
                if os.path.exists(f"{dev}/driver")
                else None
            )
            if of:
                bound[of] = (os.path.basename(dev), drv)
    nodes = []
    for root, dirs, files in os.walk(base):
        if "interrupts" in files or "interrupts-extended" in files:
            try:
                ints = (
                    be32s(open(f"{root}/interrupts", "rb").read())
                    if "interrupts" in files
                    else None
                )
            except OSError:
                ints = None
            st = (rd(f"{root}/status") or "okay").strip("\0\n ")
            real = os.path.realpath(root)
            nodes.append(
                {
                    "path": root[len(base) :] or "/",
                    "status": st,
                    "ints": ints,
                    "dev": bound.get(real, (None, None))[0],
                    "driver": bound.get(real, (None, None))[1],
                    "compat": (rd(f"{root}/compatible") or "")
                    .replace("\0", ",")
                    .strip(","),
                }
            )
    out["dt"] = nodes
    dm = subprocess.run(
        ["dmesg", "-T", "--level=err,warn,crit,alert,emerg"],
        capture_output=True,
        text=True,
    ).stdout
    out["dmesg_warn"] = dm
    dm2 = subprocess.run(["dmesg"], capture_output=True, text=True).stdout
    out["dmesg_irq"] = [
        l
        for l in dm2.splitlines()
        if re.search(r"GIC|gic|irq|IRQ|interrupt|EDAC|SError|spurious|cacheinfo|L2", l)
    ]
    print(json.dumps(out))


def parse_interrupts(text):
    rows = []
    lines = text.splitlines()
    ncpu = len(lines[0].split())
    for l in lines[1:]:
        m = re.match(r"\s*([^:]+):\s+((?:\d+\s+){%d})(.*)" % ncpu, l)
        if not m:
            continue
        rows.append(
            (
                m.group(1).strip(),
                [int(x) for x in m.group(2).split()],
                m.group(3).strip(),
            )
        )
    return ncpu, rows


def report(d):
    o = []
    p = o.append
    p(f"kernel {d['uname']}  uptime {d['uptime'].split()[0]} s")
    p(f"cmdline: {d['cmdline'].strip()}")
    ncpu, rows = parse_interrupts(d["interrupts"])
    tot = [0] * ncpu
    for _, c, _ in rows:
        for i, v in enumerate(c):
            tot[i] += v
    p(f"\n== per-CPU totals (all /proc/interrupts rows): {tot}")
    p("== rows with all-zero counts (requested, never fired):")
    for n, c, desc in rows:
        if not any(c) and not n.startswith(("ERR", "MIS")):
            p(f"  {n:6s} {desc}")
    p("== rows firing on a single CPU only (affinity-pinned or lopsided):")
    for n, c, desc in rows:
        if sum(1 for v in c if v) == 1 and sum(c) > 100:
            p(f"  {n:6s} cpu{[i for i, v in enumerate(c) if v][0]} {sum(c):9d} {desc}")
    p("== CPU2 vs others on timer / IPI rows:")
    for n, c, desc in rows:
        if n.startswith("IPI") or "arch_timer" in desc:
            p(f"  {n:6s} {c}  {desc}")
    tail = [
        l
        for l in d["interrupts"].splitlines()
        if l.strip().startswith(("ERR", "MIS", "Err", "Mis"))
    ]
    p("== ERR/MIS: " + (" | ".join(t.strip() for t in tail) or "none"))
    p("\n== /proc/irq spurious counters (non-zero 'unhandled' or count):")
    for n, v in sorted(d["proc_irq"].items(), key=lambda kv: int(kv[0])):
        sp = v["spurious"]
        m = re.search(r"unhandled (\d+)", sp)
        if m and int(m.group(1)):
            p(f"  irq {n}: {sp.replace(chr(10), ' ')}")
    p("== affinity vs effective affinity differing:")
    for n, v in sorted(d["proc_irq"].items(), key=lambda kv: int(kv[0])):
        if v["affinity"] != v["effective"] and v["effective"]:
            p(f"  irq {n}: affinity {v['affinity']} effective {v['effective']}")
    # hwirq of GICv3 SPIs seen in /proc/interrupts
    seen = {}
    for n, c, desc in rows:
        m = re.match(r"GICv3\s+(\d+)\s+(\w+)\s+(.*)", desc)
        if m:
            seen[int(m.group(1))] = (sum(c), m.group(3))
    p("\n== DT nodes with interrupts (status != disabled), driver binding vs firing:")
    for nd in d["dt"]:
        if nd["status"] == "disabled":
            continue
        ints = nd["ints"] or []
        spis = []
        for i in range(0, len(ints) - 2, 3):
            kind, num = ints[i], ints[i + 1]
            spis.append(
                ("SPI" if kind == 0 else "PPI" if kind == 1 else f"k{kind}", num)
            )
        hw = [
            (32 + n) if k == "SPI" else (16 + n) if k == "PPI" else n for k, n in spis
        ]
        fired = [f"{h}:{seen[h][0]}" for h in hw if h in seen]
        flag = ""
        if not nd["driver"]:
            flag = "  <-- NO DRIVER BOUND"
        p(f"  {nd['path']:50s} {str(spis):28s} drv={nd['driver']} fired={fired}{flag}")
    p(
        "\n== DT nodes DISABLED with an interrupt line (an SPI that may still fire unclaimed):"
    )
    for nd in d["dt"]:
        if nd["status"] == "disabled":
            ints = nd["ints"] or []
            spis = [ints[i + 1] for i in range(0, len(ints) - 2, 3) if ints[i] == 0]
            p(f"  {nd['path']:50s} SPI {spis}")
    p("\n== EDAC: " + str(d["edac"]))
    p(f"== cpuidle driver={d['cpuidle_driver']} governor={d['cpuidle_gov']}")
    for k, v in d["cpuidle"].items():
        if k.startswith("cpu2/") or k.endswith("state0"):
            p(f"  {k}: {v}")
    p("\n== cpuinfo (cpu2 block):")
    blocks = d["cpuinfo"].split("\n\n")
    p(next((b for b in blocks if "processor\t: 2" in b), blocks[0]))
    p("\n== dmesg err/warn:")
    p(d["dmesg_warn"] or "  none")
    p("\n== dmesg GIC/irq/EDAC/SError lines:")
    p("\n".join(d["dmesg_irq"][:80]))
    p(
        "\n== /sys/kernel/debug/irq/irqs entries: %d (domains: %s)"
        % (len(d["irq_debugfs"]), list(d["domains"]))
    )
    return "\n".join(o)


def main():
    if "--remote" in sys.argv:
        return remote()
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from _box import locate, ssh_argv
    from _net import LAN_SUBNET

    ip = locate(LAN_SUBNET)
    if not ip:
        sys.exit("woomera not found")
    src = open(os.path.abspath(__file__)).read()
    argv = ssh_argv(ip, "root", ["python3", "-", "--remote"])
    r = subprocess.run(argv, input=src, capture_output=True, text=True, timeout=60)
    if r.returncode:
        sys.exit(f"remote failed rc {r.returncode}: {r.stderr[-500:]}")
    d = json.loads(r.stdout)
    text = report(d)
    print(text)
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as f:
        f.write(text + "\n")


if __name__ == "__main__":
    main()
