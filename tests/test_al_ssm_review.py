# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""al_ssm port-review defects, hardware-free (#300, #301).

- #300: queue-policy MODEL of the enqueue/worker/drain logic, plus a guard that
  fails when the driver's drain gate stops matching the model. The model is a
  transcription, not the driver: it proves the interleaving loses a request
  and that the fix direction does not.
- #301: ordering of al_ssm_pci_remove(), read from the source. xfail(strict)
  until fixed; the strict flag makes the fix flip the test.
- scripts/bench-all.py bench_ssm parsers and verdicts on real devlink output.
"""

from __future__ import annotations

import importlib.util
import os
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SRC = (REPO / "modules" / "al_ssm" / "al_ssm_main.c").read_text()
sys.path.insert(0, str(REPO / "scripts"))
os.environ.setdefault("AWTO_ALLOW_DIRECT_SCRIPT", "1")

MAX_IN_FLIGHT = int(
    re.search(
        r"#define AL_SSM_MAX_IN_FLIGHT\s+(\d+)",
        (REPO / "modules" / "al_ssm" / "al_ssm_drv.h").read_text(),
    ).group(1)
)


def _func_body(name: str) -> str:
    m = re.search(rf"^(?:static )?\w[\w \*]*\b{name}\([^;{{]*\)\n\{{", SRC, re.M)
    assert m, name
    i = m.end()
    depth = 1
    while depth:
        c = SRC[i]
        depth += (c == "{") - (c == "}")
        i += 1
    return SRC[m.end() : i]


def _code(text: str) -> str:
    """C source with comments removed."""
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


# ---- #300 backlog invariant -------------------------------------------------


def test_ring_full_decision_and_backlog_insert_are_one_critical_section():
    body = _code(_func_body("al_ssm_submit_and_poll"))
    decide = _pos(body, "crypto_queue_len(&chan->backlog) ?")
    insert = _pos(body, "crypto_enqueue_request(&chan->backlog")
    between = body[decide:insert]
    assert "spin_unlock" not in between and "spin_lock" not in between
    assert _pos(body, "spin_lock_irqsave(&chan->lock, flags);") < decide
    # the only insert in the driver; there is no second lock to split it from
    assert _code(SRC).count("crypto_enqueue_request(") == 1
    assert "backlog_lock" not in SRC


def test_one_function_consumes_completions_and_every_pass_refills():
    code = _code(SRC)
    assert code.count("al_crypto_dma_completion(") == 1
    assert "al_crypto_dma_completion(" in _func_body("al_ssm_reap_locked")
    # the two completion consumers and the refill all go through service_locked
    svc = _code(_func_body("al_ssm_service_locked"))
    assert _pos(svc, "al_ssm_reap_locked") < _pos(svc, "al_ssm_fill_locked")
    assert "al_ssm_service_locked(" in _func_body("al_ssm_submit_and_poll")
    assert "al_ssm_pass_locked(" in _func_body("al_ssm_poll_timer")


def test_refill_is_not_gated_on_the_caller_having_completed_something():
    fill = _code(_func_body("al_ssm_fill_locked"))
    loop = fill[fill.index("while") : fill.index("{")]
    assert "crypto_queue_len(&chan->backlog)" in loop
    assert "completed" not in loop and "reaped" not in loop
    assert not re.search(r"if \(completed > 0\)", _code(SRC))


def test_enqueue_refills_in_the_same_critical_section():
    # older requests may be waiting while the ring has room again
    body = _code(_func_body("al_ssm_submit_and_poll"))
    ins = _pos(body, "crypto_enqueue_request(&chan->backlog")
    fill = _pos(body[ins:], "al_ssm_fill_locked") + ins
    assert "spin_unlock" not in body[ins:fill]


def test_stall_detector_sees_a_backlog_only_hang():
    body = _code(_func_body("al_ssm_stall_check"))
    cond = body[body.index("if (pending + backlog > 0 &&") :]
    assert "chan->stall_clock" in cond[: cond.index("{")]
    # the clock starts when the ring goes idle -> busy, not at the last completion
    assert "chan->stall_clock = jiffies" in _func_body("al_ssm_hw_submit_locked")


def test_inline_waiter_owns_its_result():
    # a reaper in another thread must not complete a request its submitter
    # still dereferences
    fin = _func_body("al_ssm_finish_locked")
    assert "if (rctx->inline_wait)" in fin and "list_add_tail" in fin
    body = _code(_func_body("al_ssm_submit_and_poll"))
    assert _pos(body, "rctx->inline_wait = true") < _pos(body, "for (;;)")
    assert "rctx->inline_wait = false" in body


def test_promoted_backlog_waiter_gets_its_in_progress_notification():
    assert "notify_owed = true" in _func_body("al_ssm_backlog_pop_locked")
    done = _code(_func_body("al_ssm_complete_one"))
    assert _pos(done, "rctx->notify_owed") < _pos(done, "skcipher_request_complete")
    assert "-EINPROGRESS" in done


# ---- #332 descriptor length --------------------------------------------------


def _drv_const(name: str) -> int:
    hdr = "".join(
        (REPO / "modules" / "al_ssm" / f).read_text()
        for f in ("al_ssm_drv.h", "al_hal_ssm.h")
    )
    expr = re.search(rf"#define {name}\s+(.+)", hdr).group(1)
    expr = re.sub(r"/\*.*?\*/", "", expr).strip().replace("(", "").replace(")", "")
    return eval(expr, {}, {n: _drv_const(n) for n in re.findall(r"AL_SSM_\w+", expr)})  # noqa: S307


def test_descriptor_chunk_fits_the_16_bit_length_field():
    # HAL: `len & 0xffff` (al_hal_ssm_crypto_desc.h), no check
    chunk = _drv_const("AL_SSM_MAX_DESC_LEN")
    assert 0 < chunk < 0x10000
    # data descriptors left after SA + IV (tx) and none extra (rx)
    bufs = _drv_const("AL_SSM_MAX_DATA_BUFS")
    assert bufs + 2 <= 31  # + SA + IV, HAL limit per transaction
    assert bufs * chunk >= _drv_const("AL_SSM_MAX_DATA_SIZE")


def test_a_request_is_never_one_buffer():
    add = _code(_func_body("al_ssm_add_range"))
    assert "AL_SSM_MAX_DESC_LEN" in add and "-E2BIG" in add
    # every buffer the engine sees comes from the splitter
    assert "al_ssm_add_range" in _func_body("al_ssm_sg_to_bufs")
    sub = _code(_func_body("al_ssm_prepare"))
    assert "rctx->xaction.src.bufs = rctx->src_bufs" in sub
    assert "rctx->xaction.dst.bufs = rctx->dst_bufs" in sub
    assert not re.search(r"\.len\s*=\s*rctx->nbytes", sub)


# ---- #282 crypto-API contract / #291 lengths ------------------------------------

REQUEST_PATH = (
    "al_ssm_enqueue",
    "al_ssm_prepare",
    "al_ssm_unmap",
    "al_ssm_submit_and_poll",
    "al_ssm_hw_submit_locked",
    "al_ssm_reap_locked",
    "al_ssm_fill_locked",
    "al_ssm_service_locked",
    "al_ssm_arm_poll_locked",
    "al_ssm_complete_one",
    "al_ssm_run_done",
    "al_ssm_poll_timer",
    "al_ssm_do_fallback",
)


def _algs() -> str:
    m = re.search(r"static struct skcipher_alg al_ssm_algs\[\] = \{.*?\n\};", SRC, re.S)
    return _code(m.group(0))


def test_request_path_allocates_nothing():
    # dm-crypt asks for algorithms WITHOUT CRYPTO_ALG_ALLOCATES_MEMORY
    # (drivers/md/dm-crypt.c:2307); the flag below stays unset because of this.
    for fn in REQUEST_PATH:
        body = _code(_func_body(fn))
        assert not re.search(r"dma_alloc_coherent|k[mz]alloc|GFP_|vmalloc", body), fn


def test_algs_declare_what_they_do():
    algs = _algs()
    flags = re.findall(r"cra_flags\s*=([^,]+),", algs)
    assert len(flags) == 2
    for f in flags:
        assert "CRYPTO_ALG_ASYNC" in f and "CRYPTO_ALG_NEED_FALLBACK" in f
        # not allocating, so not claiming to: the flag would hide the driver
        # from dm-crypt, its only in-kernel consumer
        assert "ALLOCATES_MEMORY" not in f


def test_requests_are_mapped_in_place_not_bounced():
    prep = _code(_func_body("al_ssm_prepare"))
    assert "dma_map_sg(dev->dev, req->src" in prep
    assert "dma_map_sg(dev->dev, req->dst" in prep
    assert "dma_map_single" in prep  # SA + IV, in the request context
    for dead in ("src_virt", "dst_virt", "iv_buf", "hw_sa"):
        assert not re.search(rf"\b{dead}\b", _code(SRC)), dead
    unmap = _code(_func_body("al_ssm_unmap"))
    assert unmap.count("dma_unmap") == 3


def test_request_context_is_dma_aligned():
    assert "skcipher_request_ctx(" not in _code(SRC)
    assert "crypto_skcipher_set_reqsize_dma" in _func_body("al_ssm_init_tfm")
    hdr = (REPO / "modules" / "al_ssm" / "al_ssm_drv.h").read_text()
    assert re.search(r"hw __aligned\(CRYPTO_DMA_ALIGN\)", hdr)
    # the fallback request carries a trailing context: it must stay last
    body = hdr[hdr.index("struct al_ssm_reqctx {") :]
    body = body[: body.index("\n};")]
    assert body.rstrip().endswith(
        "struct skcipher_request fallback_req;\t/* must be last */"
    )


def test_software_fallback_is_wired():
    init = _code(_func_body("al_ssm_init_tfm"))
    assert "crypto_alloc_skcipher(name, 0" in init
    assert "CRYPTO_ALG_NEED_FALLBACK" in init and "CRYPTO_ALG_ASYNC" in init
    # reqsize carries the fallback's request
    assert "crypto_skcipher_reqsize(ctx->fallback)" in init
    assert "crypto_free_skcipher(ctx->fallback)" in _func_body("al_ssm_exit_tfm")
    # one key, both implementations
    for fn in ("al_ssm_xts_setkey", "al_ssm_cbc_setkey"):
        assert "al_ssm_setkey_fallback" in _func_body(fn), fn
    fb = _code(_func_body("al_ssm_do_fallback"))
    assert "req->base.flags" in fb  # MAY_SLEEP/MAY_BACKLOG survive
    assert "crypto_skcipher_encrypt(subreq)" in fb


def test_length_rules_per_mode():
    chk = _code(_func_body("al_ssm_check_len"))
    cbc = chk[chk.index("AL_CRYPT_AES_CBC") : chk.index("AL_CRYPT_AES_XTS")]
    assert "!IS_ALIGNED(len, AES_BLOCK_SIZE)" in cbc and "-EINVAL" in cbc
    xts = chk[chk.index("AL_CRYPT_AES_XTS") :]
    assert re.search(r"len < AES_BLOCK_SIZE\)\s*return -EINVAL", xts)
    assert re.search(
        r"!IS_ALIGNED\(len, AES_BLOCK_SIZE\)\)\s*return 1", xts
    )  # CTS: software
    assert (
        "len > min_t(unsigned int, max_req_bytes, AL_SSM_MAX_DATA_SIZE)" in xts
    )  # oversize: software, not -EINVAL
    # lengths are decided before anything is mapped, and zero length is success
    enq = _code(_func_body("al_ssm_enqueue"))
    assert _pos(enq, "if (!req->cryptlen)") < _pos(enq, "al_ssm_check_len")
    assert re.search(r"if \(!req->cryptlen\)[^;]*\n\s*return 0;", enq)
    assert _pos(enq, "al_ssm_check_len") < _pos(enq, "al_ssm_prepare")
    # the old blanket -EINVAL for "too big" is gone
    assert "nbytes > AL_SSM_MAX_DATA_SIZE" not in _code(SRC)


def test_a_mapping_failure_falls_back_instead_of_failing():
    enq = _code(_func_body("al_ssm_enqueue"))
    prep = enq[enq.index("al_ssm_prepare(") :]
    assert "al_ssm_do_fallback" in prep[: prep.index("al_ssm_submit_and_poll")]


def test_completion_callbacks_are_bh_protected():
    done = _code(_func_body("al_ssm_run_done"))
    assert _pos(done, "local_bh_disable") < _pos(done, "al_ssm_complete_one")
    assert _pos(done, "al_ssm_complete_one") < _pos(done, "local_bh_enable")
    # the only callbacks in the driver are inside complete_one
    code = _code(SRC)
    assert code.count("skcipher_request_complete(") == 1
    assert code.count("al_ssm_complete_one(") == 2  # definition + run_done
    assert "skcipher_request_complete(" in _func_body("al_ssm_complete_one")


def test_output_iv_is_published_after_the_unmap():
    fin = _code(_func_body("al_ssm_finish_request"))
    assert _pos(fin, "al_ssm_unmap") < _pos(fin, "al_ssm_update_iv")
    prep = _code(_func_body("al_ssm_prepare"))
    # a decrypt saves its last input block before the engine can overwrite it
    assert _pos(prep, "rctx->next_iv") < _pos(prep, "dma_map_sg")


# ---- #301 remove ordering ---------------------------------------------------


def _pos(body: str, needle: str) -> int:
    assert needle in body, needle
    return body.index(needle)


def test_remove_stops_new_work_before_touching_the_engine():
    # no tfm can find the dev, no alg left, submit paths refuse, worker disabled
    body = _func_body("al_ssm_pci_remove")
    steps = [
        "g_ssm_dev = NULL",
        "crypto_unregister_skciphers",
        "dev->chan[q].stopping = true",
        "hrtimer_cancel(&dev->chan[q].poll_timer)",
        "al_ssm_quiesce(dev)",
    ]
    idx = [_pos(body, x) for x in steps]
    assert idx == sorted(idx), steps


def test_remove_quiesces_before_freeing_buffers():
    body = _func_body("al_ssm_pci_remove")
    assert _pos(body, "al_ssm_quiesce(dev)") < _pos(
        body, "al_ssm_fail_outstanding(&dev->chan[q])"
    )
    assert _pos(body, "al_ssm_fail_outstanding(&dev->chan[q])") < _pos(
        body, "al_ssm_free_channel"
    )
    # no request is completed (buffers unmapped/freed) in remove itself
    assert "al_ssm_complete_one" not in body


def test_quiesce_pauses_the_queues_then_stops_bus_mastering():
    body = _func_body("al_ssm_quiesce")
    pause = [m.start() for m in re.finditer(r"al_udma_q_pause\(", body)]
    assert len(pause) == 2
    assert max(pause) < _pos(body, "pci_clear_master")


def test_fail_outstanding_reaps_then_fails_the_rest_under_the_lock():
    body = _code(_func_body("al_ssm_fail_outstanding"))
    lock = _pos(body, "spin_lock_irqsave(&chan->lock")
    reap = _pos(body, "al_ssm_reap_locked(chan, &done)")
    pending = _pos(body, "&chan->pending")
    backlog = _pos(body, "al_ssm_backlog_pop_locked")
    unlock = _pos(body, "spin_unlock_irqrestore(&chan->lock")
    # what the engine finished is completed normally first; both lists are
    # drained under the lock, and no callback runs before it is dropped
    assert lock < reap < pending < backlog < unlock < _pos(body, "al_ssm_run_done")
    assert body.count("-ESHUTDOWN") == 2


def test_submit_refuses_once_stopping_under_the_channel_lock():
    body = _func_body("al_ssm_submit_and_poll")
    lock = _pos(body, "spin_lock_irqsave(&chan->lock, flags);")
    assert (
        lock < _pos(body, "if (chan->stopping)") < _pos(body, "al_ssm_hw_submit_locked")
    )
    # the lock is dropped between polls: the loop exits once remove started
    loop = _pos(body, "for (;;)")
    assert "chan->stopping" in body[loop:]


def test_poll_is_armed_only_under_the_lock_remove_sets_stopping_under():
    body = _func_body("al_ssm_arm_poll_locked")
    assert _pos(body, "chan->stopping") < _pos(body, "hrtimer_start")
    # the only start; the callback re-queues itself with hrtimer_forward_now
    assert _code(SRC).count("hrtimer_start(") == 1
    cb = _code(_func_body("al_ssm_poll_timer"))
    assert _pos(cb, "!chan->stopping") < _pos(cb, "hrtimer_forward_now")


def test_a_request_never_waits_on_nothing():
    # 6cf8d34: a request that is not completed inline must arm the poll timer
    body = _code(_func_body("al_ssm_submit_and_poll"))
    assert body.count("al_ssm_arm_poll_locked(chan)") >= 3
    # alone -> may spin; anyone else in flight, or no window -> async + armed
    asy = body[body.index("chan->pending_count > 1") :]
    assert _pos(asy, "al_ssm_arm_poll_locked") < _pos(asy, "return -EINPROGRESS")


def test_locked_section_only_writes_descriptors():
    # the transaction is built in prepare, outside chan->lock
    assert "rctx->xaction.src.bufs" in _func_body("al_ssm_prepare")
    sub = _code(_func_body("al_ssm_hw_submit_locked"))
    assert "memset" not in sub and "xaction.src" not in sub


def test_doorbell_is_batched_and_never_left_unrung():
    sub = _code(_func_body("al_ssm_hw_submit_locked"))
    # descriptors are written without the doorbell; rung when idle or batch full
    assert "al_crypto_dma_prepare_nodb(" in sub and "al_crypto_dma_prepare(" not in sub
    assert re.search(r"!chan->pending_count \|\| chan->db_reqs >= AL_SSM_DB_BATCH", sub)
    # a deferred request implies the timer that rings it
    deferred = sub[sub.index("else") :]
    assert "al_ssm_arm_poll_locked(chan)" in deferred[: deferred.index("atomic64_add")]
    # the only other ring is the timer, before it reaps
    tim = _code(_func_body("al_ssm_pass_locked"))
    assert _pos(tim, "al_ssm_db_flush_locked") < _pos(tim, "al_ssm_service_locked")
    assert _code(SRC).count("al_crypto_dma_doorbell(") == 1
    flush = _code(_func_body("al_ssm_db_flush_locked"))
    assert _pos(flush, "al_crypto_dma_doorbell") < _pos(flush, "chan->db_reqs = ")


def test_hal_doorbell_rings_rx_before_tx():
    hal = (REPO / "modules" / "al_ssm" / "al_hal_ssm_crypto.c").read_text()
    body = hal[hal.index("int al_crypto_dma_doorbell(") :]
    body = body[: body.index("\n}\n")]
    assert body.index("al_udma_desc_action_add(rx_udma_q") < body.index(
        "al_ssm_dma_action"
    )
    # the legacy entry point still rings rx itself
    legacy = hal[hal.index("int al_crypto_dma_prepare(") :]
    assert "AL_TRUE" in legacy[: legacy.index("}")]


def test_completion_interrupt_is_optional_and_torn_down_before_quiesce():
    code = _code(SRC)
    assert re.search(r"static bool use_irq;", code)  # off until verified on the box
    setup = _code(_func_body("al_ssm_irq_setup"))
    assert "if (!use_irq)" in setup
    # every failure leaves polling only (dev->irq stays 0)
    assert _pos(setup, "pci_enable_msix_exact") < _pos(setup, "request_irq")
    # group B is configured and masked+cleared before any vector is live (stale
    # cause stormed the first request_irq on a reload), unmasked after (#412)
    assert _pos(setup, "al_udma_iofic_config_ex") < _pos(
        setup, "al_udma_iofic_mask_adv"
    )
    assert _pos(setup, "al_udma_iofic_mask_adv") < _pos(setup, "request_irq")
    assert _pos(setup, "al_udma_iofic_clear_cause_adv") < _pos(setup, "request_irq")
    assert _pos(setup, "request_irq") < _pos(setup, "al_udma_iofic_unmask_adv")
    assert "dev->chan[q].irq = 0" in setup
    tear = _code(_func_body("al_ssm_irq_teardown"))
    assert _pos(tear, "al_udma_iofic_mask_adv") < _pos(tear, "free_irq")
    assert _pos(tear, "free_irq") < _pos(tear, "tasklet_kill")
    rem = _func_body("al_ssm_pci_remove")
    assert _pos(rem, "hrtimer_cancel") < _pos(rem, "al_ssm_irq_teardown(dev)")
    assert _pos(rem, "al_ssm_irq_teardown(dev)") < _pos(rem, "al_ssm_quiesce(dev)")
    probe = _func_body("al_ssm_pci_probe")
    assert _pos(probe, "al_ssm_devlink_init") < _pos(probe, "al_ssm_irq_setup")
    assert _pos(probe, "al_ssm_irq_setup") < _pos(probe, "crypto_register_skciphers")


def test_interrupt_and_timer_run_the_same_pass():
    # no second completion path: both go through pass_locked -> service_locked
    for fn in ("al_ssm_poll_timer", "al_ssm_irq_tasklet"):
        assert "al_ssm_pass_locked(" in _func_body(fn), fn
    assert "al_ssm_service_locked(" in _func_body("al_ssm_pass_locked")
    # the cause is unmasked only after the reap (per-queue mode masks on fire)
    tk = _code(_func_body("al_ssm_irq_tasklet"))
    assert _pos(tk, "al_ssm_pass_locked") < _pos(tk, "al_udma_iofic_unmask_adv")
    # with the interrupt live the timer is a safety net, never off
    assert "safety_poll_us" in _func_body("al_ssm_poll_ns")


def test_every_hal_call_names_the_requests_queue():
    code = _code(SRC)
    # one lock, ring, pending list, backlog and timer per queue; no queue 0 left
    assert "dev->channel" not in code and "&dev->channel" not in code
    for call in (
        "al_crypto_dma_prepare_nodb",
        "al_crypto_dma_doorbell",
        "al_crypto_dma_completion",
    ):
        for m in re.finditer(rf"{call}\(([^;]*);", code):
            assert "chan->qid" in m.group(1), m.group(0)
    assert "rctx->chan = &dev->chan[raw_smp_processor_id() % dev->nq]" in _code(
        _func_body("al_ssm_prepare")
    )
    # a request stays on the queue it was submitted to until it completes
    assert "rctx->chan" in _func_body("al_ssm_submit_and_poll")


def test_only_an_idle_lone_request_spins_and_stats_are_opt_in():
    body = _code(_func_body("al_ssm_submit_and_poll"))
    assert "chan->pending_count > 1 || streaming || !inline_poll_us" in body
    assert "streaming = now - chan->last_submit_ns" in body
    # the timing counters cost CPU: only under the stats parameter
    assert re.search(r"static bool stats;", _code(SRC))
    for m in re.finditer(r"ktime_get_ns\(\)", _code(SRC)):
        pre = _code(SRC)[max(0, m.start() - 60) : m.start()]
        assert "stats" in pre, pre


def test_sa_is_built_at_setkey_not_per_request():
    prep = _code(_func_body("al_ssm_prepare"))
    assert "al_crypto_hw_sa_init(" not in prep and "memset(&sa" not in prep
    assert "ctx->sa_tmpl" in prep and "al_crypto_hw_sa_set_enc_iv" in prep
    for fn in ("al_ssm_xts_setkey", "al_ssm_cbc_setkey"):
        assert "al_ssm_build_sa(ctx)" in _func_body(fn), fn
    assert "memzero_explicit(&ctx->sa_tmpl" in _func_body("al_ssm_exit_tfm")


def test_tfm_holds_a_device_reference():
    assert "al_ssm_dev_get()" in _func_body("al_ssm_init_tfm")
    assert "al_ssm_dev_put(ctx->dev)" in _func_body("al_ssm_exit_tfm")
    assert "g_ssm_dev" not in _func_body("al_ssm_init_tfm")
    assert "kref_get" in _func_body("al_ssm_dev_get")
    assert "kfree" in _func_body("al_ssm_dev_release")
    # probe keeps its own reference (and the pci_dev, which requests unmap
    # through); remove drops it last
    assert "pci_dev_get(pdev)" in _func_body("al_ssm_pci_probe")
    assert "pci_dev_put(dev->pdev)" in _func_body("al_ssm_dev_release")
    assert "kref_init(&dev->ref)" in _func_body("al_ssm_pci_probe")
    remove = _func_body("al_ssm_pci_remove")
    assert remove.rindex("al_ssm_dev_put(dev)") > remove.rindex("pci_disable_device")


def test_probe_refuses_while_tfms_from_the_last_bind_live():
    # the static al_ssm_algs[] cannot be re-registered under a live tfm
    assert "atomic_read(&g_ssm_tfms)" in _func_body("al_ssm_pci_probe")


# ---- bench-all --ssm parsers and verdicts -----------------------------------


def _stress():
    spec = importlib.util.spec_from_file_location(
        "bench_all", REPO / "scripts" / "bench-all.py"
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# real output, #182 comments 2026-10-09
DIAG = (
    "driver: al_ssm version: 2.0.4 crypto_registered: true in_flight: 0 submitted: 180 "
    "completed: 180 errors: 0 poll_cycles: 0 since_last_completion_ms: 170797798 "
    "hw_pending: 0 backlog: 0 max_in_flight: 64 ring_size: 256"
)
SHOW = (
    "pci/0000:00:04.0: reporter ssm   state healthy error 0 recover 0\n"
    "pci/0000:00:05.0: reporter dma   state healthy error 0 recover 0\n"
)


CRYPTO_PROC = """name         : xts(aes)
driver       : xts-aes-al-ssm
priority     : 400
type         : skcipher
async        : yes

name         : xts(aes)
driver       : xts-aes-ce
priority     : 300
type         : skcipher
async        : no

name         : xts(aes)
driver       : xts-aes-neon
priority     : 200
type         : skcipher
async        : no
"""


def test_crypto_bench_names_the_driver_af_alg_can_reach():
    # #267: AF_ALG masks ASYNC out, so the highest priority is not the answer
    from unittest import mock

    src = _stress()._CRYPTO_REMOTE_SCRIPT
    fn = src[src.index("def active_driver") : src.index("class _BenchTimeout")]
    ns = {"re": re}
    exec(fn, ns)  # noqa: S102 - repo-owned snippet
    with mock.patch("builtins.open", mock.mock_open(read_data=CRYPTO_PROC)):
        assert ns["active_driver"]("xts(aes)") == "xts-aes-ce"


def test_stress_parsers():
    mod = _stress()
    d = mod.parse_ssm_diag(DIAG)
    assert d["submitted"] == "180" and d["in_flight"] == "0" and d["backlog"] == "0"
    assert int(d["max_in_flight"]) == MAX_IN_FLIGHT
    assert mod.find_ssm_bdf(SHOW) == "0000:00:04.0"
    assert mod.find_ssm_bdf("pci/0000:00:05.0: reporter dma") is None


def test_ssm_verdicts():
    mod = _stress()
    before = mod.parse_ssm_diag(DIAG)
    after = mod.parse_ssm_diag(
        DIAG.replace("submitted: 180", "submitted: 244").replace(
            "completed: 180", "completed: 244"
        )
    )
    assert mod.judge_ssm(before, after, True) == []
    assert "data mismatch" in mod.judge_ssm(before, after, False)[0]
    # CE served the writes: the engine saw nothing
    assert any("no ops" in f for f in mod.judge_ssm(before, before, True))
    stuck = mod.parse_ssm_diag(
        DIAG.replace("in_flight: 0", "in_flight: 3").replace(
            "submitted: 180", "submitted: 244"
        )
    )
    assert any("no quiesce" in f for f in mod.judge_ssm(before, stuck, True))
    assert any("completed" in f for f in mod.judge_ssm(before, stuck, True))
    assert mod.judge_ssm(before, {}, True)  # empty diagnose never passes
