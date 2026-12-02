# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""scripts/bench-all.py pure logic, offline: health, baseline, idle, snapshots.

Each test feeds the function the text the box would have produced; nothing
here opens a socket.
"""

import functools
import importlib.util
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "scripts"))


@functools.cache
def _mod():
    spec = importlib.util.spec_from_file_location(
        "bench_all", REPO / "scripts" / "bench-all.py"
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# ---- health ----------------------------------------------------------------

HEALTH_OK = """@@kernel
7.3.0-rc6-6bd513f+
@@vermagic
al_eth_10g 7.3.0-rc6-6bd513f+ SMP preempt mod_unload aarch64
@@link
enp0s1 speed=100 carrier=1 oper=up
enp0s2 speed=10000 carrier=1 oper=up
@@stats
enp0s1 rx_errors=0 rx_crc_errors=0 tx_errors=0
enp0s2 rx_errors=0 rx_crc_errors=0 tx_errors=0
@@coalesce
enp0s1 Adaptive RX: off  TX: n/a
enp0s2 Adaptive RX: off  TX: n/a
@@qstats
enp0s1 queue_0_rx_refill_fail:0 queue_0_rx_empty_ring:0 queue_1_rx_refill_fail:0
enp0s2 queue_0_rx_refill_fail:0 queue_0_rx_empty_ring:0 queue_1_rx_empty_ring:0
@@dmesg
[  10.0] al_eth 0000:00:01.0: of_irq_parse_pci: failed with rc=-22
[  11.0] EXT4-fs (sda2): mounted
"""


def _health(text, state=None):
    m = _mod()
    state = state or m.HealthState()
    checks, metrics = m.judge_health(m.parse_sections(text), state)
    return {n: (ok, d) for n, ok, d in checks}, metrics, state


def test_health_clean_box_passes_and_records_link_speed():
    checks, metrics, _ = _health(HEALTH_OK)
    assert all(ok for ok, _ in checks.values()), checks
    assert metrics == {
        "link enp0s1 speed Mbps": 100.0,
        "link enp0s2 speed Mbps": 10000.0,
    }


def test_health_vermagic_mismatch_fails():
    bad = HEALTH_OK.replace("7.3.0-rc6-6bd513f+ SMP", "7.3.0-rc5-aaaaaaa SMP")
    assert _health(bad)[0]["health al_eth module"][0] is False


def test_health_missing_module_file_is_not_a_literal_modinfo_vermagic():
    # #315: modinfo's error text was parsed as the vermagic ("modinfo:").
    bad = HEALTH_OK.replace("al_eth_10g 7.3.0-rc6-6bd513f+ SMP", "al_eth_10g ?")
    ok, detail = _health(bad)[0]["health al_eth module"]
    assert not ok and "al_eth_10g vermagic=?" in detail and "modinfo:" not in detail


def test_health_no_al_eth_module_loaded_fails_with_reason():
    bad = HEALTH_OK.replace(
        "al_eth_10g 7.3.0-rc6-6bd513f+ SMP preempt mod_unload aarch64\n", ""
    )
    ok, detail = _health(bad)[0]["health al_eth module"]
    assert not ok and "no al_eth module loaded" in detail


def test_health_ramoops_boot_line_is_not_an_oops():
    # #315: 'Oops' matched inside 'ramoops'.
    line = "[    0.0] OF: reserved mem: (2048 KiB) map non-reusable ramoops@92000000"
    assert _mod().dmesg_trouble(line) == []
    assert _mod().dmesg_trouble("[ 5.0] Oops: 0000 [#1] SMP")


def test_health_carrier_down_fails():
    bad = HEALTH_OK.replace(
        "speed=10000 carrier=1 oper=up", "speed= carrier=0 oper=down"
    )
    checks, metrics, _ = _health(bad)
    assert checks["health link enp0s2"][0] is False
    assert "link enp0s2 speed Mbps" not in metrics


def test_health_counters_one_shot_nonzero_fails():
    bad = HEALTH_OK.replace("enp0s2 rx_errors=0", "enp0s2 rx_errors=7")
    assert _health(bad)[0]["health MAC counters"][0] is False


def test_health_counters_judge_growth_not_history():
    m = _mod()
    state = m.HealthState()
    old = HEALTH_OK.replace("enp0s2 rx_errors=0", "enp0s2 rx_errors=7")
    m.judge_health(m.parse_sections(old), state)  # first look: 7 errors exist
    again = {n: ok for n, ok, _ in m.judge_health(m.parse_sections(old), state)[0]}
    assert again["health MAC counters"] is True  # unchanged: not a new finding
    grown = old.replace("rx_errors=7", "rx_errors=9")
    third = {n: ok for n, ok, _ in m.judge_health(m.parse_sections(grown), state)[0]}
    assert third["health MAC counters"] is False


def test_health_tx_drop_counters_fail():
    bad = HEALTH_OK.replace(
        "enp0s1 queue_0_rx_refill_fail:0",
        "enp0s1 queue_0_tx_csum_err:3 queue_0_rx_refill_fail:0",
    )
    ok, detail = _health(bad)[0]["health queue drop counters"]
    assert ok is False and "enp0s1 tx_csum_err 0->3" in detail


def test_health_queue_counters_shortfall_fails_and_sums_queues():
    bad = HEALTH_OK.replace("queue_1_rx_empty_ring:0", "queue_1_rx_empty_ring:2")
    ok, detail = _health(bad)[0]["health queue drop counters"]
    assert ok is False and "enp0s2 rx_empty_ring 0->2" in detail
    assert _health(HEALTH_OK)[0]["health queue drop counters"][0] is True


def test_health_queue_counters_growth_only_after_first_look():
    m = _mod()
    state = m.HealthState()
    old = HEALTH_OK.replace(
        "queue_0_rx_refill_fail:0 queue_0_rx_empty_ring:0 queue_1_rx",
        "queue_0_rx_refill_fail:5 queue_0_rx_empty_ring:0 queue_1_rx",
        1,
    )
    assert not _health(old, state)[0]["health queue drop counters"][0]  # one-shot
    again = _health(old, state)[0]["health queue drop counters"][0]
    assert again is True  # unchanged: not a new finding


def test_health_queue_counters_missing_data_fails():
    gone = HEALTH_OK.replace(
        "queue_0_rx_refill_fail:0 queue_0_rx_empty_ring:0 queue_1_rx_empty_ring:0", ""
    )
    assert _health(gone)[0]["health queue drop counters"][0] is False


def test_health_adaptive_moderation_on_fails():
    # #304: the port shipped with adaptive moderation ON; vendor default is OFF
    on = HEALTH_OK.replace("enp0s2 Adaptive RX: off", "enp0s2 Adaptive RX: on ")
    ok, detail = _health(on)[0]["health adaptive moderation off"]
    assert ok is False and "enp0s2" in detail
    assert _health(HEALTH_OK)[0]["health adaptive moderation off"][0] is True


def test_health_adaptive_moderation_missing_data_fails():
    gone = HEALTH_OK.replace("enp0s1 Adaptive RX: off  TX: n/a\n", "")
    assert _health(gone)[0]["health adaptive moderation off"][0] is False


def test_health_kernel_log_trouble_fails_but_benign_does_not():
    bad = (
        HEALTH_OK
        + "[  12.0] ------------[ cut here ]------------\n[ 12.1] WARNING: CPU: 1 PID: 4 at foo\n"
    )
    checks = _health(bad)[0]
    assert checks["health kernel log"][0] is False
    assert _health(HEALTH_OK)[0]["health kernel log"][0] is True


def test_health_script_scopes_dmesg_to_the_marker():
    m = _mod()
    assert "sed -n '/bench-all mark X/,$p'" in m._health_script("bench-all mark X")
    assert "dmesg | cat" in m._health_script(None)


def test_health_missing_sections_fail_instead_of_crashing():
    checks, _, _ = _health("@@kernel\n7.3.0\n")
    assert checks["health al_eth module"][0] is False
    assert checks["health link enp0s1"][0] is False
    assert checks["health MAC counters"][0] is False


# ---- baseline and regressions ----------------------------------------------


def test_regression_needs_a_drop_past_the_tolerance():
    m = _mod()
    base = {"eth 10G host->box": 8590.0, "dma dma0chan0 xor iops": 12743.0}
    ok = {"eth 10G host->box": 8000.0, "dma dma0chan0 xor iops": 10500.0}
    assert m.find_regressions(ok, base) == []  # -6.9% eth, -17.6% dma: inside
    bad = {"eth 10G host->box": 7000.0, "dma dma0chan0 xor iops": 9000.0}
    keys = {f.key for f in m.find_regressions(bad, base)}
    assert keys == {"regress:eth 10G host->box", "regress:dma dma0chan0 xor iops"}


def test_a_faster_run_or_a_missing_metric_is_never_a_regression():
    m = _mod()
    base = {"eth 1G host->box": 93.9, "sata sdb": 200.0}
    assert m.find_regressions({"eth 1G host->box": 940.0}, base) == []


def test_link_downshift_is_flagged_at_zero_tolerance():
    m = _mod()
    base = {"link enp0s2 speed Mbps": 10000.0, "usb sda link": 5000.0}
    cur = {"link enp0s2 speed Mbps": 1000.0, "usb sda link": 480.0}
    assert len(m.find_regressions(cur, base)) == 2
    assert m.find_regressions(base, base) == []


def test_tolerances_per_metric_family():
    m = _mod()
    assert m.tolerance_for("dma dma0chan0 copy iops") == m.DMA_TOLERANCE
    assert m.tolerance_for("eth 10G box->host") == m.REGRESSION_THRESHOLD
    assert m.tolerance_for("link enp0s1 speed Mbps") == 0.0


def test_failed_checks_become_hard_findings_and_skips_do_not():
    m = _mod()
    checks = [("dma copy+xor", False, "xor0: 3 failures"), ("dma", True, "SKIPPED: x")]
    f = m.failure_findings(checks)
    assert [x.key for x in f] == ["fail:dma copy+xor"] and f[0].hard


def test_wedge_signs():
    m = _mod()
    assert m.is_wedged([("crypto", False, "remote script failed (rc=124): x")])
    assert m.is_wedged([("dma stop", False, "engine presumed wedged, reboot")])
    assert not m.is_wedged([("eth 1G", False, "iperf3 client hung past 25s")])
    assert not m.is_wedged([("dma", True, "SKIPPED rc=124")])  # a skip is not a fail


def test_load_baseline_reads_snapshots_and_tolerates_absence(tmp_path):
    m = _mod()
    f = tmp_path / "b.json"
    f.write_text('{"metrics": {"a": 1, "b": 2.5}, "kernel": "x"}')
    assert m.load_baseline(f) == {"a": 1.0, "b": 2.5}
    assert m.load_baseline(tmp_path / "nope.json") == {}
    f.write_text("not json")
    assert m.load_baseline(f) == {}


def test_committed_baseline_names_real_metrics():
    m = _mod()
    base = m.load_baseline(REPO / "bench-history" / "baseline.json")
    assert base["dma dma0chan0 copy iops"] == 13716.0
    assert base["dma dma0chan0 xor iops"] == 12743.0
    assert base["eth 10G host->box"] > 8000 and base["eth 1G host->box"] < 100


# ---- report on change ------------------------------------------------------


def test_tracker_reports_a_failure_once_then_clears():
    m = _mod()
    t = m.ChangeTracker(confirm=2)
    f = m.Finding("fail:x", "x broke")
    assert t.update([f]) == ([f], [])
    assert t.update([f]) == ([], [])  # persists: silent
    assert t.update([f]) == ([], [])
    assert t.update([]) == ([], ["fail:x"])
    assert t.update([f]) == ([f], [])  # back again: new news


def test_tracker_needs_consecutive_cycles_to_report_a_regression():
    m = _mod()
    t = m.ChangeTracker(confirm=2)
    r = m.Finding("regress:eth", "eth slow", hard=False)
    assert t.update([r]) == ([], [])
    assert t.update([]) == ([], [])  # one noisy cycle: forgotten
    assert t.update([r]) == ([], [])
    assert t.update([r]) == ([r], [])
    assert t.update([r]) == ([], [])


# ---- snapshot diffing ------------------------------------------------------


def test_compare_metrics_flags_drops_past_threshold_only():
    m = _mod()
    rows = m.compare_metrics({"a": 100.0, "b": 100.0, "c": 5.0}, {"a": 89.0, "b": 95.0})
    by = {r[0]: r for r in rows}
    assert by["a"][4] is True and by["b"][4] is False
    assert by["c"][2] is None and by["c"][4] is False  # missing in B: not a regression


# ---- idle detection --------------------------------------------------------

PROBE_IDLE = """@@now
1000000
@@load
0.23 0.06 0.02 1/156 2489
@@dmatest
N
@@procs
systemd
sshd
kworker/R-dm_bufio_cache
ps
@@sessions
ttyS0 999000
pts/0 998000
"""


def _probe(text=PROBE_IDLE):
    m = _mod()
    return m, m.parse_probe(text)


def test_probe_parses_and_an_idle_box_has_no_blockers():
    m, p = _probe()
    assert p["load1"] == 0.23 and p["dmatest"] == "N"
    assert p["sessions"] == [("ttyS0", 1000), ("pts/0", 2000)]
    assert m.box_busy_reasons(p) == []


def test_a_garbled_probe_is_none_not_idle():
    m = _mod()
    assert m.parse_probe("") is None
    assert m.parse_probe("@@now\nxx\n@@load\n0.1 0 0\n") is None


def test_load_dmatest_and_busy_processes_each_block():
    m, p = _probe()
    p["load1"] = 1.3
    assert any("load 1.30" in r for r in m.box_busy_reasons(p))
    assert m.box_busy_reasons(p, check_load=False) == []  # our own load mid-cycle
    p["dmatest"] = "Y"
    assert any("dmatest run" in r for r in m.box_busy_reasons(p, check_load=False))
    _, p = _probe(
        PROBE_IDLE.replace("sshd", "iperf3\nfio").replace("ps\n", "dma0chan0-copy\n")
    )
    why = " ".join(m.box_busy_reasons(p))
    assert "fio, iperf3" in why and "dmatest threads" in why


def test_a_recently_active_login_blocks_but_a_stale_one_does_not():
    m, p = _probe()
    p["sessions"] = [("pts/1", 30), ("ttyS0", 7200)]
    why = m.box_busy_reasons(p)
    assert len(why) == 1 and "pts/1" in why[0]
    assert m.box_busy_reasons(p, allow_sessions=True) == []


def test_local_work_blocks_but_our_own_idle_run_and_the_idle_server_do_not():
    m = _mod()
    ps = (
        "100 python3 scripts/bench-all.py --idle\n"
        "101 /usr/bin/python3 /repo/scripts/ssh-woomera.py -- uptime\n"
        "102 python3 dev.py publish-fedora\n"
        "103 iperf3 -c 192.168.25.42 -t 30\n"
        "104 iperf3 -s -p 5701\n"
    )
    why = m.local_busy_reasons(ps, "", set())
    assert any("publish-fedora" in w for w in why)
    assert any("iperf3 -c" in w for w in why)
    assert not any("bench-all" in w or "5701" in w for w in why)
    assert m.local_busy_reasons("102 python3 dev.py publish-fedora\n", "", {102}) == []
    assert m.local_busy_reasons("", "ESTAB 0 0 a:5701 b:4444\n", set())


def test_interruptible_wait_returns_early_when_stopped():
    import threading
    import time

    m = _mod()
    stop = threading.Event()
    stop.set()
    t0 = time.monotonic()
    m.interruptible_wait(stop, 60.0)
    assert time.monotonic() - t0 < 1.0
    m.interruptible_wait(threading.Event(), 0.0)  # zero wait: no loop


# ---- the idle policy, with fake collaborators -------------------------------


def _runner(probe_answers, reports, baseline=None, starved_after=3):
    m = _mod()
    probes = iter(probe_answers)
    suite_reports = iter(reports)
    emitted, logged = [], []

    def probe(check_load):
        return next(probes)

    def suite(gate):
        r = next(suite_reports)
        if isinstance(r, Exception):
            raise r
        return r

    run = m.IdleRunner(
        probe, suite, emitted.append, logged.append, baseline or {}, starved_after
    )
    return m, run, emitted, logged


def _report(m, checks, metrics=None):
    r = m.Report(echo=False)
    for name, ok, detail in checks:
        r.add(name, ok, detail)
    r.metrics.update(metrics or {})
    return r


def test_idle_runner_is_silent_when_everything_passes(capsys):
    m = _mod()
    ok = _report(
        m, [("dma copy+xor", True, "fine")], {"dma dma0chan0 xor iops": 12700.0}
    )
    m, run, emitted, logged = _runner(
        [[], []], [ok, ok], {"dma dma0chan0 xor iops": 12743.0}
    )
    assert run.step() == "ran" and run.step() == "ran"
    assert emitted == []
    assert capsys.readouterr().out == ""  # Report(echo=False) prints nothing


def test_idle_runner_skips_a_busy_box_without_running_the_suite():
    m, run, emitted, logged = _runner([["load 2.00 > 0.75"]], [])
    assert run.step() == "skipped"
    assert emitted == [] and "load 2.00" in logged[0]


def test_idle_runner_reports_a_failure_once_and_its_recovery():
    m = _mod()
    bad = _report(m, [("dma copy+xor", False, "xor0: 3 failures")])
    good = _report(m, [("dma copy+xor", True, "fine")])
    m, run, emitted, _ = _runner([[], [], [], []], [bad, bad, good, good])
    for _ in range(4):
        run.step()
    assert len(emitted) == 2
    assert emitted[0].startswith("FAIL dma copy+xor: xor0")
    assert emitted[1] == "RECOVERED fail:dma copy+xor"


def test_idle_runner_reports_a_confirmed_regression_not_a_blip():
    m = _mod()
    slow = _report(m, [("eth 10G host->box", True, "x")], {"eth 10G host->box": 5000.0})
    fine = _report(m, [("eth 10G host->box", True, "x")], {"eth 10G host->box": 8600.0})
    base = {"eth 10G host->box": 8590.0}
    m, run, emitted, _ = _runner([[]] * 4, [slow, fine, slow, slow], base)
    for _ in range(4):
        run.step()
    assert len(emitted) == 1 and emitted[0].startswith("REGRESSION eth 10G host->box")


def test_idle_runner_discards_an_interrupted_cycle():
    m = _mod()
    bad = _report(m, [("dma copy+xor", False, "boom")])
    m, run, emitted, logged = _runner(
        [[], []], [m.CycleInterrupted(["session on pts/0 active 3 s ago"]), bad]
    )
    assert run.step() == "interrupted"
    assert emitted == []  # no bogus result from a cycle that was fought over
    assert any("discarded" in line for line in logged)


def test_idle_runner_stops_on_a_wedge():
    m = _mod()
    wedged = _report(
        m,
        [("dma stop", False, "dmatest would not stop: engine presumed wedged, reboot")],
    )
    m, run, emitted, _ = _runner([[]], [wedged])
    assert run.step() == "wedged"
    assert any(e.startswith("WEDGED") for e in emitted)


def test_idle_runner_says_so_once_when_idle_is_never_reached():
    m, run, emitted, _ = _runner([["busy"]] * 5, [], starved_after=3)
    for _ in range(5):
        run.step()
    assert len(emitted) == 1 and emitted[0].startswith("STARVED not idle for 3")


# ---- v6 hop-by-hop csum offload (#297) --------------------------------------


def test_v6_sender_script_is_valid_python_and_names_the_target():
    m = _mod()
    script = m.v6_sender_script("fd6a::1", 5703, "enp0s2", 100)
    body = script.split("<<'PY'\n", 1)[1].rsplit("\nPY", 1)[0]
    compile(body, "<remote>", "exec")
    assert "'fd6a::1', 5703" in body and "'enp0s2'.encode()" in body
    assert "IPV6_HOPOPTS" in body and "range(100)" in body


def test_v6_exthdr_all_arrive_passes():
    m = _mod()
    checks = m.judge_v6_exthdr(
        "10G", {"ctl": 100, "hbh": 100}, {"ctl": 100, "hbh": 100}
    )
    assert all(ok for _, ok, _ in checks) and len(checks) == 2


def test_v6_exthdr_lost_headers_fail_only_the_csum_check():
    m = _mod()
    by = {
        n: ok
        for n, ok, _ in m.judge_v6_exthdr(
            "10G", {"ctl": 100, "hbh": 100}, {"ctl": 100, "hbh": 0}
        )
    }
    assert by == {
        "eth 10G v6 control udp": True,
        "eth 10G v6 hop-by-hop udp csum": False,
    }


def test_v6_exthdr_lost_control_does_not_blame_the_offload():
    m = _mod()
    checks = m.judge_v6_exthdr("1G", {"ctl": 100, "hbh": 100}, {"ctl": 60, "hbh": 60})
    assert [n for n, _, _ in checks] == ["eth 1G v6 control udp"]
    assert checks[0][1] is False


def test_v6_sent_parse():
    m = _mod()
    assert m.parse_v6_sent("junk\nSENT ctl=100 hbh=99\n") == {"ctl": 100, "hbh": 99}
    assert m.parse_v6_sent("Traceback...") is None


# ---- usb-fio (#360) --------------------------------------------------------

LSUSB_T = """/:  Bus 001.Port 001: Dev 001, Class=root_hub, Driver=xhci_hcd/1p, 480M
/:  Bus 002.Port 001: Dev 001, Class=root_hub, Driver=xhci_hcd/1p, 10000M
    |__ Port 001: Dev 003, If 0, Class=Mass Storage, Driver=uas, 5000M
    |__ Port 002: Dev 004, If 0, Class=Vendor Specific Class, Driver=r8152, 5000M
/:  Bus 003.Port 001: Dev 001, Class=root_hub, Driver=xhci_hcd/1p, 480M
    |__ Port 001: Dev 002, If 0, Class=Mass Storage, Driver=usb-storage, 480M
"""


def test_parse_lsusb_t_mass_storage_only():
    got = _mod().parse_lsusb_t(LSUSB_T)
    assert got == [
        {"bus": 2, "dev": 3, "driver": "uas", "speed": 5000.0},
        {"bus": 3, "dev": 2, "driver": "usb-storage", "speed": 480.0},
    ]


def test_parse_lsusb_t_empty_bus():
    assert _mod().parse_lsusb_t(LSUSB_T.splitlines()[0]) == []


def test_parse_usb_sys_and_transport_fallback():
    m = _mod()
    sysinfo = m.parse_usb_sys(
        "SYS sde 174c 1051 480 usb-storage 3 2\nSYS sdf 152d 0578 5000 - 2 3\njunk\n"
    )
    assert sysinfo["sde"]["vidpid"] == "174c:1051"
    assert sysinfo["sde"]["speed"] == 480.0
    assert sysinfo["sdf"]["driver"] is None
    t = m.usb_transport(sysinfo["sdf"], m.parse_lsusb_t(LSUSB_T))
    assert t["driver"] == "uas"
    assert m.bot_quirk_hint("152d:0578") == "usb-storage.quirks=152d:0578:u"


LSBLK_JSON = {
    "blockdevices": [
        {"name": "sdd", "path": "/dev/sdd", "tran": "sata", "type": "disk",
         "rota": False, "disc-gran": 512, "disc-max": 2147450880, "model": "Samsung SSD 850"},
        {"name": "sda", "path": "/dev/sda", "tran": "sata", "type": "disk",
         "rota": True, "disc-gran": 0, "disc-max": 0},
        {"name": "sde", "path": "/dev/sde", "tran": "usb", "type": "disk",
         "rota": False, "disc-gran": "0", "disc-max": "0"},
        {"name": "zram0", "type": "disk", "tran": None, "rota": False},
        {"name": "sdd1", "type": "part"},
    ]
}  # fmt: skip


def test_lsblk_helpers():
    m = _mod()
    disks = m.lsblk_disks(LSBLK_JSON)
    assert [d["name"] for d in disks] == ["sdd", "sda", "sde", "zram0"]
    assert m.sata_reference(disks)["name"] == "sdd"
    assert m.trim_supported(disks[0]) and not m.trim_supported(disks[2])
    assert m.sata_reference([disks[1]]) is None


FIO_JSON = (
    "fio: some banner\n"
    '{"jobs":[{"read":{"bw_bytes":41000000,"iops":40.0,"clat_ns":{"mean":25000000.0}},'
    '"write":{"bw_bytes":0,"iops":0.0,"clat_ns":{"mean":0.0}}}]}\n'
)


def test_parse_fio_json():
    r = _mod().parse_fio_json(FIO_JSON)
    assert r == {"mbps": 41.0, "iops": 40.0, "clat_us": 25000.0}
    assert _mod().parse_fio_json("fio: error") is None
    assert _mod().parse_fio_json('{"jobs": []}') is None


def test_fio_cmd_read_is_readonly_write_is_bounded():
    m = _mod()
    rd = m.fio_cmd("/dev/sde", "randread", "4k", 32, 10, False)
    assert "--readonly" in rd and "--size" not in rd and "--rw=randread" in rd
    wr = m.fio_cmd("/dev/sde", "write", "1M", 32, 10, True)
    assert "--readonly" not in wr and "--size=1G" in wr
    assert all(not j[4] for j in m.FIO_READ_JOBS)
    assert all(j[4] for j in m.FIO_WRITE_JOBS)


def test_usb_fio_skips_with_no_usb_disk(monkeypatch):
    m = _mod()
    probe = (
        "@@lsblk\n"
        + __import__("json").dumps({"blockdevices": [LSBLK_JSON["blockdevices"][1]]})
        + "\n@@lsusb\n/:  Bus 001.Port 001: Dev 001, Class=root_hub, Driver=xhci_hcd/1p, 480M\n@@sys\n"
    )
    monkeypatch.setattr(m, "run_remote", lambda *a, **k: (0, probe))
    rep = m.Report(echo=False)
    m.bench_usb_fio("h", "p", rep)
    assert all(ok for _, ok, _ in rep.checks)
    assert any("no USB mass-storage disk" in d for _, _, d in rep.checks)


# ---- pool fio / nfs --------------------------------------------------------

CPU_PAIR = (
    "@@cpu0 cpu  100 0 100 700 100 0 0 0 0 0\n"
    "{}\n"
    "@@cpu1 cpu  200 0 200 800 100 0 0 0 0 0\n"
)


def test_parse_cpu_busy_excludes_idle_and_iowait():
    # delta: user 100 sys 100 idle 100 iowait 0 -> 200/300
    assert abs(_mod().parse_cpu_busy(CPU_PAIR) - 66.667) < 0.01


def test_parse_cpu_busy_none_on_missing_or_zero_delta():
    m = _mod()
    assert m.parse_cpu_busy("no markers") is None
    same = "@@cpu0 cpu  1 0 1 1 1\n@@cpu1 cpu  1 0 1 1 1\n"
    assert m.parse_cpu_busy(same) is None


def test_parse_fio_cpu_json_carries_cpu():
    fio = (
        '{"jobs":[{"write":{"bw_bytes":150000000,"iops":143.0,'
        '"clat_ns":{"mean":7000000}},"read":{}}]}'
    )
    text = CPU_PAIR.replace("{}", fio)
    r = _mod().parse_fio_cpu_json(text, True)
    assert r["mbps"] == 150.0 and round(r["cpu_busy"]) == 67


def test_pool_fio_cmd_incompressible_and_layout_untimed():
    m = _mod()
    c = m.pool_fio_cmd("/mnt/t/bench/seq/f", "write", "1M", 16, None)
    assert "--refill_buffers" in c and "--buffer_compress_percentage=0" in c
    assert "--time_based" not in c and "--size=8G" in c
    assert "--runtime=30 --time_based" in m.pool_fio_cmd("/x", "read", "4k", 1, 30)


def test_pool_fio_refuses_existing_bench_dataset(monkeypatch):
    m = _mod()
    calls = []

    def fake(host, pw, script, timeout=60):
        calls.append(script)
        return 0, "tank/bench\n"

    monkeypatch.setattr(m, "run_remote", fake)
    rep = m.Report(echo=False)
    m.bench_pool_fio("h", "p", rep, "tank")
    assert not rep.checks[0][1] and "already exists" in rep.checks[0][2]
    assert not any("destroy" in c for c in calls)


# ---- eth port binding (#315) ------------------------------------------------


def test_iperf_server_bound_to_port_under_test():
    m = _mod()
    argv = m.iperf_server_argv("192.0.2.9", "enpX", 5603)
    assert argv[argv.index("--bind-dev") + 1] == "enpX"
    assert argv[argv.index("-B") + 1] == "192.0.2.9"


def test_iperf_client_uses_bind_dev_not_percent_scope():
    m = _mod()
    argv = m.iperf_client_argv("192.0.2.9", "192.0.2.1", "enpH", 5603, 5)
    assert argv[argv.index("--bind-dev") + 1] == "enpH"
    assert "--bidir" in argv and not any("%" in a for a in argv)


def test_throughput_above_link_speed_fails_with_reason():
    m = _mod()
    ok, why = m.judge_throughput(864.0, 100.0)
    assert not ok and "INVALID" in why and "100 Mb/s" in why
    assert m.judge_throughput(94.0, 100.0)[0]
    assert m.judge_throughput(9380.0, 10000.0)[0]


def test_throughput_unknown_link_speed_is_not_judged():
    m = _mod()
    assert m.judge_throughput(864.0, None)[0]
    assert m._speed_mbps("-1\n") is None and m._speed_mbps("1000\n") == 1000.0


def test_eth_pairs_identify_box_port_by_mac():
    m = _mod()
    macs = {p["box_mac"] for p in m.ETH_PAIRS}
    assert macs == {m._box.MAC_1G, m._box.MAC_10G}


def test_eth_pair_starts_server_bound_and_resolves_iface_by_mac(monkeypatch):
    m = _mod()
    scripts = []

    def fake(host, pw, script, timeout=60):
        scripts.append(script)
        if "/sys/class/net/*" in script:
            return 0, "renamed0\n"
        if "ip -4 -o addr" in script:
            return 0, "2: renamed0 inet 192.0.2.9/24\n"
        return 0, "up"

    def stop(argv, **k):
        if argv[0] == "iperf3":
            raise RuntimeError("stop before the client runs")
        return m.subprocess.CompletedProcess(argv, 0, "", "")

    monkeypatch.setattr(m, "run_remote", fake)
    monkeypatch.setattr(m, "_local_ip", lambda i: "192.0.2.1")
    monkeypatch.setattr(m.subprocess, "run", stop)
    pair = {**m.ETH_PAIRS[1], "dev_iface": "enpH"}
    try:
        m.bench_eth_pair("h", "p", pair, 1, m.Report(echo=False))
    except RuntimeError:
        pass
    server = next(s for s in scripts if "nohup" in s)
    assert "--bind-dev renamed0" in server and "-B 192.0.2.9" in server
