// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Annapurna Labs Alpine NAND controller driver.
 *
 * Copyright (C) 2013 Annapurna Labs Ltd.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 *
 * Ported from the vendor 4.1.37 driver to the v7.3 nand subsystem (#208).
 * The command sequencing and the HW-ECC read/write page paths are the
 * vendor's; the glue around them is rewritten against the current API.
 *
 * Deliberately on chip->legacy: the HW-ECC read path calls chip->legacy.cmdfunc
 * (READOOB/RNDOUT) itself mid-page, which has no exec_op() equivalent. Porting
 * to exec_op() would mean redesigning that path, not porting it.
 */

#include <linux/clk.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/mtd/rawnand.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "al_hal_nand.h"

#define AL_NAND_NAME "al-nand"

/* ONFI SDR modes 0-5: the rows of al_nand_timing_params_set()'s table. */
#define AL_NAND_ONFI_MODES 6

/* tWC_min (ns) per ONFI SDR mode, from the ONFI SDR timing-mode table; the
 * same values as onfi_sdr_timings[] in drivers/mtd/nand/raw/nand_timings.c. */
static const u16 al_nand_onfi_twc_ns[AL_NAND_ONFI_MODES] = {
	100, 45, 35, 30, 25, 20
};

/* Cap on the ONFI mode (#275): param, else DT max-onfi-timing-mode, else none
 * (the core then starts at the chip's best reported mode). */
static int max_timing_mode = -1;
module_param(max_timing_mode, int, 0444);
MODULE_PARM_DESC(max_timing_mode,
		 "Highest ONFI SDR timing mode 0-5; -1 = DT max-onfi-timing-mode, absent = chip's best");

/* Below this many zero bits across the whole OOB, treat the page as erased.
 * BCH reports an uncorrectable error on an all-0xff page, so without this an
 * erased block reads as a hard ECC failure. Vendor value. */
#define AL_NAND_MAX_BIT_FLIPS 4

/* 4 KiB page / 224 B OOB on the MT29F8G08 fitted here; 1 KiB is slack. */
#define AL_NAND_MAX_OOB_SIZE SZ_1K

/*
 * Command-FIFO drain poll - CMD/ADDRESS entries only.
 *   waits for:  the controller's command FIFO to go empty
 *   expected:   a 32-entry FIFO (AL_NAND_CMD_FIFO_DEPTH) at 375 MHz drains in
 *               well under 1 us; the device-side cycle is tWH/tWRP, tens of ns
 *   limit:      64 us (1 us polls, timed by ktime) - ~64x the worst case,
 *               the floor at which udelay(1) granularity is still meaningful
 *   on expiry:  -ETIMEDOUT with the limit and elapsed time; the caller aborts
 *
 * NOT the bound while an array operation is in flight (nand->array_busy): an
 * entry behind it retires only once the DEVICE asserts ready, so its duration
 * is tPROG/tBERS, orders of magnitude larger. See AL_NAND_RDY_POLL_FLOOR_MS
 * and al_nand_wait_cmd_fifo_empty() (#276).
 */
#define AL_NAND_CMD_FIFO_POLL_US 64

/*
 * Command-FIFO drain behind data-out (nand->data_out_pending, #320).
 *   waits for:  the controller to clock buffered data + parity to the device
 *   expected:   (one codeword + ecc_bytes) x tWC of the programmed ONFI mode
 *   limit:      1.25x that, plus AL_NAND_CMD_FIFO_POLL_US for the CMD entries
 *   on expiry:  as above. See al_nand_cmd_fifo_limit_us().
 */
#define AL_NAND_DATA_OUT_MARGIN_NUM 5
#define AL_NAND_DATA_OUT_MARGIN_DEN 4

/*
 * Device ready/busy poll - a FIFO containing a WAIT_FOR_READY entry.
 *   waits for:  the device to finish PROGRAM or ERASE and assert ready, which
 *               is what retires the WAIT_FOR_READY entry and empties the FIFO
 *   expected:   tPROG/tBERS, read from the chip's OWN ONFI parameter page into
 *               chip->parameters.onfi (us) - self-reporting, so it cannot go
 *               stale against a datasheet. Logged at attach.
 *   limit:      per chip, 1.25x the larger of the two; this 10 ms floor covers
 *               a non-ONFI device that reports neither. Mainline's own legacy
 *               nand_wait() uses a flat 400 ms for the same wait.
 *   on expiry:  -ETIMEDOUT naming the operation, the limit and the elapsed
 *               time; the caller aborts and the error reaches the MTD core
 */
#define AL_NAND_RDY_POLL_FLOOR_MS 10

/* 1.25x the worst case per CLAUDE.md - tight enough that an expiry means a
 * real fault, not a slow chip. */
#define AL_NAND_RDY_MARGIN_NUM 5
#define AL_NAND_RDY_MARGIN_DEN 4

/*
 * Data-buffer interrupt wait.
 *   waits for:  BUF_RDRDY/BUF_WRRDY after a code-word read/write command
 *   expected:   tR (page read) on the MT29F8G08 is 75 us max per datasheet;
 *               tPROG 600 us max
 *   limit:      20 ms - ~33x tPROG, and the ONFI ceiling for any single
 *               page-level operation on an SLC device
 *   on expiry:  -ETIMEDOUT with the mask logged; the read/write aborts
 */
#define AL_NAND_IRQ_TIMEOUT_MS 20

struct al_nand_data {
	struct nand_chip chip;
	struct nand_controller controller;
	struct device *dev;

	struct al_nand_ctrl_obj nand_obj;
	struct al_nand_ecc_config ecc_config;
	struct al_nand_dev_properties dev_props;
	struct al_nand_extra_dev_properties ext_props;
	void __iomem *pbs_base;

	/* read_byte() emulation: the controller has no byte read, so a 4-byte
	 * code word is fetched and handed out one byte at a time. -1 = empty. */
	u8 word_cache[4];
	int cache_pos;

	u32 cw_size;
	unsigned long clk_khz;

	/* HW ECC parity: ecc_bytes (the HAL's per-codeword spare count x
	 * codewords) at OOB ecc_offset. v7.3 dropped struct nand_ecclayout. */
	u32 ecc_offset;
	u32 ecc_bytes;

	/* Programmed ONFI mode and its tWC_min (ps), set by setup_interface();
	 * twc_ps sizes the data-out FIFO bound. max_mode caps the core's pick. */
	u8 timing_mode;
	u32 twc_ps;
	u8 max_mode;
	const char *max_mode_src;

	/* write_buf() or SPARE_WRITE_COUNT queued data the controller may not
	 * have clocked out yet; cleared once the command FIFO drains. */
	bool data_out_pending;

	struct completion complete;
	int irq;

	/* nfc_int_en is read-modify-written by the ISR and by waiters; irq_lock
	 * serialises the HAL's int_enable()/int_disable(), irq_armed is the set
	 * of bits a waiter currently wants. See "interrupts". */
	spinlock_t irq_lock;
	u32 irq_armed;

	/* Ready/busy bound, derived from the chip's ONFI tPROG/tBERS in
	 * attach_chip(). See AL_NAND_RDY_POLL_FLOOR_MS. */
	unsigned int rdy_poll_ms;

	/* Per-operation error latch. cmd_ctrl(), read_buf(), read_byte() and
	 * write_buf() cannot return an error to the core; they record it here
	 * with al_nand_err_set() and the hooks that CAN return one report it
	 * with al_nand_err_report(). See "error latch" below. */
	int op_err;

	/* The core's nand_wait(), wrapped by al_nand_waitfunc(). */
	int (*core_waitfunc)(struct nand_chip *chip);

	/* A PROGRAM or ERASE has been started and waitfunc() has not yet seen
	 * it finish. While set, the command FIFO may hold an entry that retires
	 * only when the DEVICE is ready - see al_nand_wait_cmd_fifo_empty(). */
	bool array_busy;

	/* Fault injection, debugfs (#292). See al_nand_inject_timeout(). */
	atomic_t inject_irq_timeout;
	bool inject_any;
	bool in_reread;
	u32 inject_fired;
	struct dentry *debugfs;

	u8 oob[AL_NAND_MAX_OOB_SIZE];
};

static inline struct al_nand_data *to_al_nand(struct nand_chip *chip)
{
	return container_of(chip, struct al_nand_data, chip);
}

/*
 * Addressing RMN: 2903
 *
 * The controller's non-manual NAND timing parameters are wrong and cost
 * performance, so the driver programs them by hand from the ONFI mode.
 */
#define NAND_CLK_CYCLES(khz, nsec) ((nsec) * (khz) / 1000000)

static int al_nand_timing_params_set(struct al_nand_device_timing *timing,
				     u8 mode, unsigned long khz)
{
	/* Per-mode ONFI SDR timings in ns, converted to controller clocks.
	 * Columns: tSETUP tHOLD tWRP tRR tWB tWH tINTCMD. readDelay is 3 ns
	 * in every mode. Vendor table, unchanged. */
	static const u16 ns[6][7] = {
		{ 14, 22, 54, 43, 206, 32, 86 },
		{ 14, 14, 27, 22, 104, 19, 43 },
		{ 14, 14, 19, 22, 104, 16, 43 },
		{ 14, 14, 16, 22, 104, 11, 27 },
		{ 14, 14, 14, 22, 104, 11, 27 },
		{ 14, 14, 14, 22, 104, 11, 27 },
	};

	if (mode >= ARRAY_SIZE(ns))
		return -EINVAL;

	timing->tSETUP = NAND_CLK_CYCLES(khz, ns[mode][0]);
	timing->tHOLD = NAND_CLK_CYCLES(khz, ns[mode][1]);
	timing->tWRP = NAND_CLK_CYCLES(khz, ns[mode][2]);
	timing->tRR = NAND_CLK_CYCLES(khz, ns[mode][3]);
	timing->tWB = NAND_CLK_CYCLES(khz, ns[mode][4]);
	timing->tWH = NAND_CLK_CYCLES(khz, ns[mode][5]);
	timing->tINTCMD = NAND_CLK_CYCLES(khz, ns[mode][6]);
	timing->readDelay = NAND_CLK_CYCLES(khz, 3);

	return 0;
}

/******************************************************************************/
/******************************* error latch **********************************/
/******************************************************************************/

/*
 * The core's legacy callbacks cmd_ctrl(), read_buf(), read_byte() and
 * write_buf() return void/u8, so a failure inside them has nowhere to go. It is
 * latched here instead, and EVERY hook that does return an int reports it:
 * ecc.{read,write}_page{,_raw}, ecc.{read,write}_oob and waitfunc (which ends
 * every PROGRAM and ERASE).
 *
 * - First error wins; reporting clears the latch.
 * - Not reset at the start of an op: the status read in nand_check_wp() runs
 *   before the page hook and its failure must still be reported.
 * - The chip lock serialises ops, so one latch per chip is enough.
 */
static void al_nand_err_set(struct al_nand_data *nand, int err)
{
	if (err && !nand->op_err)
		nand->op_err = err;
}

/* Fold the latch into ret: a latched error beats a "success" ret. */
static int al_nand_err_report(struct al_nand_data *nand, int ret)
{
	int err = nand->op_err;

	nand->op_err = 0;

	return err ? err : ret;
}

/* What a failed read hands back instead of stale bytes. 0xff has
 * NAND_STATUS_FAIL set, so a status read fails the PROGRAM/ERASE it checks. */
#define AL_NAND_READ_POISON 0xff

/******************************************************************************/
/******************************* interrupts ***********************************/
/******************************************************************************/

/* The HAL's nfc_int_en update is a read-modify-write: always under irq_lock. */
static void al_nand_irq_arm(struct al_nand_data *nand, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&nand->irq_lock, flags);
	nand->irq_armed |= mask;
	al_nand_int_enable(&nand->nand_obj, mask);
	spin_unlock_irqrestore(&nand->irq_lock, flags);
}

static void al_nand_irq_disarm(struct al_nand_data *nand, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&nand->irq_lock, flags);
	nand->irq_armed &= ~mask;
	al_nand_int_disable(&nand->nand_obj, mask);
	spin_unlock_irqrestore(&nand->irq_lock, flags);
}

static irqreturn_t al_nand_isr(int irq, void *dev_id)
{
	struct al_nand_data *nand = dev_id;
	u32 pending;

	spin_lock(&nand->irq_lock);
	pending = al_nand_int_status_get(&nand->nand_obj) & nand->irq_armed;
	if (pending) {
		nand->irq_armed &= ~pending;
		al_nand_int_disable(&nand->nand_obj, pending);
		complete(&nand->complete);
	}
	spin_unlock(&nand->irq_lock);

	/* IRQF_SHARED: not ours unless a bit we armed is asserted. */
	return pending ? IRQ_HANDLED : IRQ_NONE;
}

/*
 * Wait until one of irq_mask is actually asserted.
 *
 * The completion is only a wakeup, for any armed bit. The status register is
 * the truth: a bare wait_for_completion() once returned a READID with BUF_RDRDY
 * clear, and the caller read the same stale 4 bytes for every address.
 */
static int al_nand_wait_for_irq(struct al_nand_data *nand, u32 irq_mask)
{
	unsigned long deadline =
		jiffies + msecs_to_jiffies(AL_NAND_IRQ_TIMEOUT_MS);
	u32 status;

	/* Nothing armed can complete() between waits (see disarm below), so a
	 * count left over from the previous wait is stale. */
	reinit_completion(&nand->complete);
	al_nand_irq_arm(nand, irq_mask);

	for (;;) {
		status = al_nand_int_status_get(&nand->nand_obj);
		if (status & irq_mask) {
			/* Do not leave the bit enabled for the next operation. */
			al_nand_irq_disarm(nand, irq_mask);
			return 0;
		}

		if (time_after(jiffies, deadline))
			break;

		wait_for_completion_timeout(&nand->complete,
					    max(1UL, deadline - jiffies));
	}

	dev_err(nand->dev,
		"irq timeout after %u ms: wanted 0x%x, status 0x%x\n",
		AL_NAND_IRQ_TIMEOUT_MS, irq_mask, status);
	al_nand_irq_disarm(nand, irq_mask);

	return -ETIMEDOUT;
}

/******************************************************************************/
/**************************** command plumbing ********************************/
/******************************************************************************/

static void al_nand_cw_size_get(int num_bytes, u32 *cw_size, u32 *cw_count)
{
	num_bytes = AL_ALIGN_UP(num_bytes, 4);

	if (num_bytes < *cw_size)
		*cw_size = num_bytes;

	if (num_bytes % *cw_size)
		*cw_size = num_bytes / 4;

	*cw_count = num_bytes / *cw_size;
}

/* A byte-count command is split across two FIFO entries, low byte first. */
static void al_nand_send_byte_count_cmd(struct al_nand_ctrl_obj *obj,
					enum al_nand_command_type cmd_id,
					u16 len)
{
	al_nand_cmd_single_execute(obj,
				   AL_NAND_CMD_SEQ_ENTRY(cmd_id, len & 0xff));
	al_nand_cmd_single_execute(
		obj, AL_NAND_CMD_SEQ_ENTRY(cmd_id, (len >> 8) & 0xff));
}

/*
 * Drain a FIFO whose last entry is WAIT_FOR_READY, i.e. wait out tPROG/tBERS.
 * Separate from the CMD/ADDRESS drain because the two differ by ~4 orders of
 * magnitude. See AL_NAND_RDY_POLL_FLOOR_MS.
 */
static int al_nand_wait_dev_ready(struct al_nand_data *nand, const char *op)
{
	unsigned long start = jiffies;
	unsigned long deadline = start + msecs_to_jiffies(nand->rdy_poll_ms) + 1;

	do {
		if (al_nand_cmd_buff_is_empty(&nand->nand_obj))
			goto drained;
		cond_resched();
	} while (time_before(jiffies, deadline));

	if (al_nand_cmd_buff_is_empty(&nand->nand_obj))
		goto drained;

	dev_err(nand->dev,
		"%s: device not ready after %u ms (elapsed %u ms)\n", op,
		nand->rdy_poll_ms, jiffies_to_msecs(jiffies - start));

	return -ETIMEDOUT;

drained:
	nand->data_out_pending = false;
	return 0;
}

/*
 * FIFO drain bound: 64 us for CMD/ADDRESS entries alone; behind data-out add
 * 1.25 x (one codeword + ecc_bytes) x tWC. Only the limit grows - a FIFO that
 * drains sooner returns as soon as it does.
 */
static unsigned int al_nand_cmd_fifo_limit_us(struct al_nand_data *nand)
{
	unsigned long ns;

	if (!nand->data_out_pending)
		return AL_NAND_CMD_FIFO_POLL_US;

	ns = DIV_ROUND_UP((unsigned long)(nand->chip.ecc.size + nand->ecc_bytes) *
				  nand->twc_ps, 1000);

	return AL_NAND_CMD_FIFO_POLL_US +
	       DIV_ROUND_UP(ns * AL_NAND_DATA_OUT_MARGIN_NUM,
			    AL_NAND_DATA_OUT_MARGIN_DEN * 1000);
}

/*
 * Drain the FIFO after a CMD/ADDRESS/SPARE entry; op and arg name it in the log.
 * Bound: al_nand_cmd_fifo_limit_us().
 *
 * While an array operation is in flight the entry cannot retire before the
 * device is ready, so the ready bound applies instead. Applying the 64 us bound
 * there latched a timeout on every erase (#276), which waitfunc() then reported
 * while tBERS was still running (#302).
 */
static int al_nand_wait_cmd_fifo_empty(struct al_nand_data *nand,
				       const char *op, unsigned int arg)
{
	unsigned int limit_us;
	ktime_t start;
	s64 elapsed_us;

	if (nand->array_busy)
		return al_nand_wait_dev_ready(nand, "command behind array op");

	/* Common case: already empty, no clock read. */
	if (al_nand_cmd_buff_is_empty(&nand->nand_obj))
		goto drained;

	limit_us = al_nand_cmd_fifo_limit_us(nand);
	start = ktime_get();
	do {
		udelay(1);
		if (al_nand_cmd_buff_is_empty(&nand->nand_obj))
			goto drained;
		elapsed_us = ktime_us_delta(ktime_get(), start);
	} while (elapsed_us < limit_us);

	/* Preempted between the poll and the clock read: look once more. */
	if (al_nand_cmd_buff_is_empty(&nand->nand_obj))
		goto drained;

	dev_err(nand->dev,
		"%s 0x%x: command FIFO still busy after %lld us (limit %u us, %s)\n",
		op, arg, elapsed_us, limit_us,
		nand->data_out_pending ? "behind data-out" : "cmd/addr only");

	return -ETIMEDOUT;

drained:
	nand->data_out_pending = false;
	return 0;
}

static void al_nand_cmd_ctrl(struct nand_chip *chip, int dat,
			     unsigned int ctrl)
{
	struct al_nand_data *nand = to_al_nand(chip);
	enum al_nand_command_type type;
	u32 cmd;
	int ret;

	if (!(ctrl & (NAND_CLE | NAND_ALE)))
		return;

	nand->cache_pos = -1;

	type = ((ctrl & NAND_CTRL_CLE) == NAND_CTRL_CLE) ?
		       AL_NAND_COMMAND_TYPE_CMD :
		       AL_NAND_COMMAND_TYPE_ADDRESS;

	cmd = AL_NAND_CMD_SEQ_ENTRY(type, dat & 0xff);
	dev_dbg(nand->dev, "cmd_ctrl: %s 0x%02x (ctrl 0x%x)\n",
		type == AL_NAND_COMMAND_TYPE_CMD ? "CMD" : "ADDR",
		dat & 0xff, ctrl);

	/* ERASE2 and PAGEPROG start the array operation; cleared by waitfunc(). */
	if (type == AL_NAND_COMMAND_TYPE_CMD &&
	    (dat == NAND_CMD_ERASE2 || dat == NAND_CMD_PAGEPROG))
		nand->array_busy = true;

	al_nand_cmd_single_execute(&nand->nand_obj, cmd);

	/* The entry is a CMD/ADDRESS cycle; bound chosen by array_busy and
	 * data_out_pending (RNDIN behind write_buf()). */
	al_nand_err_set(nand, al_nand_wait_cmd_fifo_empty(
				      nand, type == AL_NAND_COMMAND_TYPE_CMD ?
						    "CMD" : "ADDR", dat & 0xff));

	if (dat == NAND_CMD_PAGEPROG && (ctrl & NAND_CLE)) {
		cmd = AL_NAND_CMD_SEQ_ENTRY(
			AL_NAND_COMMAND_TYPE_WAIT_FOR_READY, 0);
		al_nand_cmd_single_execute(&nand->nand_obj, cmd);

		/* tPROG, not FIFO drain - the controller holds this entry
		 * until the device asserts ready. */
		ret = al_nand_wait_dev_ready(nand, "PAGEPROG");
		al_nand_err_set(nand, ret);
		if (!ret)
			nand->array_busy = false;

		al_nand_wp_set_enable(&nand->nand_obj, 1);
		al_nand_tx_set_enable(&nand->nand_obj, 0);
	}
}

static void al_nand_select_chip(struct nand_chip *chip, int cs)
{
	struct al_nand_data *nand = to_al_nand(chip);

	if (cs < 0)
		return;

	al_nand_dev_select(&nand->nand_obj, cs);
}

static int al_nand_dev_ready(struct nand_chip *chip)
{
	struct al_nand_data *nand = to_al_nand(chip);

	return al_nand_dev_is_ready(&nand->nand_obj);
}

/*
 * debugfs inject_irq_timeout: consume one count if the scope matches (the
 * erased-page re-read, or any read with inject_on=any). The caller has already
 * drained the transfer, so the data FIFO holds no leftovers for the next read.
 */
static bool al_nand_inject_timeout(struct al_nand_data *nand, int len)
{
	int left;

	if (!nand->inject_any && !nand->in_reread)
		return false;

	left = atomic_dec_if_positive(&nand->inject_irq_timeout);
	if (left < 0)
		return false;

	nand->inject_fired++;
	dev_warn(nand->dev,
		 "inject: %d-byte read reported as irq timeout (%s, %d left)\n",
		 len, nand->in_reread ? "erased-page re-read" : "any", left);

	return true;
}

/*
 * Fetch len bytes (a multiple of 4) from the data FIFO. On failure the error is
 * latched and the rest of buf is poisoned, never left holding whatever the
 * caller had there.
 */
static int al_nand_read_words(struct al_nand_data *nand, u8 *buf, int len)
{
	u32 cw_size = nand->cw_size;
	u8 *start = buf;
	int total = len;
	u32 cw_count;
	int ret;

	/* The controller moves whole 4-byte words, and a pending read_byte()
	 * cache would make this read start mid-word. */
	if (WARN_ON(len & 3) || WARN_ON(nand->cache_pos != -1)) {
		ret = -EINVAL;
		goto fail;
	}

	al_nand_cw_size_get(len, &cw_size, &cw_count);
	al_nand_cw_config(&nand->nand_obj, cw_size, cw_count);

	while (cw_count--)
		al_nand_send_byte_count_cmd(
			&nand->nand_obj,
			AL_NAND_COMMAND_TYPE_DATA_READ_COUNT, cw_size);

	while (len > 0) {
		ret = al_nand_wait_for_irq(nand, AL_NAND_INTR_STATUS_BUF_RDRDY);
		if (ret)
			goto fail;

		/* al_nand_data_buff_read(), NOT a memcpy from
		 * al_nand_data_buff_base_get(). The data buffer is a FIFO
		 * REGISTER at one fixed address, not a memory window: the HAL
		 * reads it with repeated al_reg_read32() on the same address
		 * and tracks cw_size_remaining/cw_count_remaining itself. The
		 * vendor driver's memcpy walks ascending addresses instead,
		 * which reads past the register - on the box that returned the
		 * same `d0 ad d0 ba` for every address. */
		if (al_nand_data_buff_read(&nand->nand_obj, cw_size, 0, 0,
					   buf)) {
			dev_err(nand->dev, "data_buff_read failed (cw %u)\n",
				cw_size);
			ret = -EIO;
			goto fail;
		}

		dev_dbg(nand->dev, "read_buf: cw %u, first %*ph\n", cw_size,
			min(cw_size, 8U), buf);
		buf += cw_size;
		len -= cw_size;
	}

	if (al_nand_inject_timeout(nand, total)) {
		buf = start;
		len = total;
		ret = -ETIMEDOUT;
		goto fail;
	}

	return 0;

fail:
	memset(buf, AL_NAND_READ_POISON, len);
	al_nand_err_set(nand, ret);

	return ret;
}

static void al_nand_read_buf(struct nand_chip *chip, u8 *buf, int len)
{
	/* void by the core's contract; the error is latched by the callee. */
	al_nand_read_words(to_al_nand(chip), buf, len);
}

/* The controller has no byte read; fetch a 4-byte word and hand it out. */
static u8 al_nand_read_byte(struct nand_chip *chip)
{
	struct al_nand_data *nand = to_al_nand(chip);
	u8 ret;

	if (nand->cache_pos == -1) {
		/* On failure leave the cache empty: handing out cache[0] would
		 * be the previous read's byte, e.g. an old "ready, pass". */
		if (al_nand_read_words(nand, nand->word_cache,
				       sizeof(nand->word_cache)))
			return AL_NAND_READ_POISON;
		nand->cache_pos = 0;
	}

	ret = nand->word_cache[nand->cache_pos++];
	if (nand->cache_pos == sizeof(nand->word_cache))
		nand->cache_pos = -1;

	return ret;
}

static void al_nand_write_buf(struct nand_chip *chip, const u8 *buf, int len)
{
	struct al_nand_data *nand = to_al_nand(chip);
	u32 cw_size = chip->ecc.size;
	u32 cw_count;
	int ret;

	/* Whole 4-byte words only, as read_buf(): the HAL steps 4 at a time. */
	if (WARN_ON(len & 3)) {
		al_nand_err_set(nand, -EINVAL);
		return;
	}

	al_nand_tx_set_enable(&nand->nand_obj, 1);
	al_nand_wp_set_enable(&nand->nand_obj, 0);

	al_nand_cw_size_get(len, &cw_size, &cw_count);
	al_nand_cw_config(&nand->nand_obj, cw_size, cw_count);

	while (cw_count--)
		al_nand_send_byte_count_cmd(
			&nand->nand_obj,
			AL_NAND_COMMAND_TYPE_DATA_WRITE_COUNT, cw_size);

	/* The next FIFO drain waits for this data to reach the device. */
	nand->data_out_pending = true;

	while (len > 0) {
		/* write_buf() is void: latch the failure, see "error latch". */
		ret = al_nand_wait_for_irq(nand, AL_NAND_INTR_STATUS_BUF_WRRDY);
		if (ret) {
			al_nand_err_set(nand, ret);
			return;
		}

		/* al_nand_data_buff_write(), NOT a memcpy - and only correct
		 * since the HAL fix that pointed it at obj->data_buff_base
		 * instead of the no-wrapper register. See al_nand_read_buf(). */
		if (al_nand_data_buff_write(&nand->nand_obj, cw_size, buf)) {
			dev_err(nand->dev, "data_buff_write failed (cw %u)\n",
				cw_size);
			al_nand_err_set(nand, -EIO);
			return;
		}
		buf += cw_size;
		len -= cw_size;
	}

	/* WP re-enable and TX disable happen in al_nand_cmd_ctrl() after
	 * PAGEPROG + WAIT_FOR_READY, so all data is known written first. */
}

/*
 * Ends every PROGRAM and ERASE, so a latched error reaches the core on any of
 * them - including PAGEPROG's own ready timeout, which is latched by cmd_ctrl()
 * and nowhere else.
 *
 * core_waitfunc() runs even with an error latched: it is what waits out the
 * device. Returning first would end nand_erase_op() mid-tBERS with the chip
 * still busy for the next command (#302).
 */
static int al_nand_waitfunc(struct nand_chip *chip)
{
	struct al_nand_data *nand = to_al_nand(chip);
	int status = nand->core_waitfunc(chip);

	nand->array_busy = false;

	return al_nand_err_report(nand, status);
}

/******************************************************************************/
/********************************* OOB layout *********************************/
/******************************************************************************/

/* HW ECC parity is one region, [ecc_offset, ecc_offset + ecc_bytes) (#275).
 * Bytes 0..1 are the bad-block marker; free OOB is the rest, either side. */
static int al_nand_ooblayout_ecc(struct mtd_info *mtd, int section,
				 struct mtd_oob_region *region)
{
	struct al_nand_data *nand = to_al_nand(mtd_to_nand(mtd));

	if (section)
		return -ERANGE;

	region->offset = nand->ecc_offset;
	region->length = nand->ecc_bytes;

	return 0;
}

static int al_nand_ooblayout_free(struct mtd_info *mtd, int section,
				  struct mtd_oob_region *region)
{
	struct al_nand_data *nand = to_al_nand(mtd_to_nand(mtd));
	u32 ecc_end = nand->ecc_offset + nand->ecc_bytes;
	bool head = nand->ecc_offset > 2;

	/* Section 0: [2, ecc_offset) if non-empty; then [ecc_end, oobsize). */
	if (head && section == 0) {
		region->offset = 2;
		region->length = nand->ecc_offset - 2;
		return 0;
	}

	if (section == (head ? 1 : 0) && ecc_end < mtd->oobsize) {
		region->offset = ecc_end;
		region->length = mtd->oobsize - ecc_end;
		return 0;
	}

	return -ERANGE;
}

static const struct mtd_ooblayout_ops al_nand_ooblayout_ops = {
	.ecc = al_nand_ooblayout_ecc,
	.free = al_nand_ooblayout_free,
};

/******************************************************************************/
/********************************* HW ECC *************************************/
/******************************************************************************/

/* HW BCH calls every blank page uncorrectable (all-0xff has no valid parity),
 * so an uncorrectable verdict must be re-tested. Checks data AND parity per
 * codeword via the core helper - the OOB alone cannot tell a blank page from
 * one written without parity (#274). Returns max bitflips, -EBADMSG for a
 * genuinely uncorrectable page, or the I/O error if the re-read itself failed
 * (#292). */
static int al_nand_erased_or_bad(struct nand_chip *chip, u8 *buf, int page)
{
	struct al_nand_data *nand = to_al_nand(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	int eccsize = chip->ecc.size;
	int eccbytes = chip->ecc.bytes;
	int max_flips = 0;
	int i, stat, ret;

	/* Raw re-read: the ECC path already rewrote buf and dropped the parity.
	 * A failed read_buf() leaves 0xff in buf/oob_poi and only latches the
	 * error, which would pass the check below as a blank page. */
	nand->in_reread = true;
	ret = nand_read_page_op(chip, page, 0, buf, mtd->writesize);
	if (!ret)
		ret = nand_read_oob_op(chip, page, 0, chip->oob_poi,
				       mtd->oobsize);
	nand->in_reread = false;
	ret = al_nand_err_report(nand, ret);
	if (ret)
		return ret;

	for (i = 0; i < chip->ecc.steps; i++) {
		u8 *data = buf + i * eccsize;
		u8 *ecc = chip->oob_poi + nand->ecc_offset + i * eccbytes;

		stat = nand_check_erased_ecc_chunk(data, eccsize, ecc, eccbytes,
						   NULL, 0, chip->ecc.strength);
		if (stat < 0)
			return -EBADMSG;
		max_flips = max(max_flips, stat);
	}

	return max_flips;
}

static int al_nand_ecc_read_page(struct nand_chip *chip, u8 *buf,
				 int oob_required, int page)
{
	struct al_nand_data *nand = to_al_nand(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	int uncorr, corr, ret;

	/* Toggle TX to clear the TX/RX ECC state machine. */
	al_nand_tx_set_enable(&nand->nand_obj, 1);
	al_nand_tx_set_enable(&nand->nand_obj, 0);

	al_nand_uncorr_err_clear(&nand->nand_obj);
	al_nand_corr_err_clear(&nand->nand_obj);
	al_nand_ecc_set_enabled(&nand->nand_obj, 1);

	/* The ECC engine needs the OOB before the data, so read the OOB into
	 * the controller first, then rewind the column to 0 for the data. */
	chip->legacy.cmdfunc(chip, NAND_CMD_READOOB, nand->ecc_offset, page);
	al_nand_send_byte_count_cmd(&nand->nand_obj,
				    AL_NAND_COMMAND_TYPE_SPARE_READ_COUNT,
				    nand->ecc_bytes);

	chip->legacy.cmdfunc(chip, NAND_CMD_RNDOUT, 0x00, -1);
	chip->legacy.read_buf(chip, buf, mtd->writesize);

	uncorr = al_nand_uncorr_err_get(&nand->nand_obj);
	corr = al_nand_corr_err_get(&nand->nand_obj);

	al_nand_ecc_set_enabled(&nand->nand_obj, 0);

	/* A command or data-FIFO failure above means buf is poison and the
	 * ECC flags describe nothing. Report it, don't interpret them. */
	ret = al_nand_err_report(nand, 0);
	if (ret)
		return ret;

	/* The ECC engine consumed the OOB above; a caller that wants it gets a
	 * separate raw read, as al_nand_erased_or_bad() does. */
	if (oob_required) {
		ret = nand_read_oob_op(chip, page, 0, chip->oob_poi,
				       mtd->oobsize);
		ret = al_nand_err_report(nand, ret);
		if (ret)
			return ret;
	}

	if (uncorr) {
		int flips = al_nand_erased_or_bad(chip, buf, page);

		/* The re-read failed: buf is poison, not a blank page. */
		if (flips < 0 && flips != -EBADMSG)
			return flips;

		if (flips < 0) {
			mtd->ecc_stats.failed++;
			dev_err(nand->dev,
				"uncorrectable ECC error in page %d (total %u)\n",
				page, mtd->ecc_stats.failed);
		} else if (flips > 0) {
			/* Blank page with bitflips: report as corrected so the
			 * core raises -EUCLEAN and UBI scrubs before it decays. */
			mtd->ecc_stats.corrected += flips;
			return flips;
		}
	}

	if (corr) {
		mtd->ecc_stats.corrected++;
		dev_dbg(nand->dev, "corrected ECC error in page %d\n", page);

		/*
		 * CORR_ERR is one sticky bit per page, not a count, so the real
		 * flip count is unknown (1..strength). Report the worst case:
		 * it is >= mtd->bitflip_threshold, so the core returns -EUCLEAN
		 * and UBI scrubs the block. ecc_stats.corrected is therefore
		 * pages, not bits.
		 */
		return chip->ecc.strength;
	}

	return 0;
}

/* The controller reads whole code words only; a sub-page read would have to
 * discard a partial word, which the ECC engine cannot be asked to do. */
static int al_nand_ecc_read_subpage(struct nand_chip *chip, u32 offs, u32 len,
				    u8 *buf, int page)
{
	return -ENOTSUPP;
}

/*
 * The core's nand_write_page() calls this and NOTHING else - it issues no SEQIN
 * and no PAGEPROG of its own, so the whole program sequence belongs here. The
 * port had dropped both halves and written only the data buffer, which is why
 * nandwrite exited 0 on a page that stayed erased (#208).
 */
static int al_nand_ecc_write_page(struct nand_chip *chip, const u8 *buf,
				  int oob_required, int page)
{
	struct al_nand_data *nand = to_al_nand(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	u32 cmd;
	int ret;

	/* The controller generates the OOB parity itself and has no pass that
	 * also merges caller OOB bytes: refuse a request for it, quietly. */
	if (oob_required)
		return -ENOTSUPP;

	al_nand_ecc_set_enabled(&nand->nand_obj, 1);

	/* SEQIN + address cycles + write_buf(); failures there are latched. */
	ret = nand_prog_page_begin_op(chip, page, 0, buf, mtd->writesize);
	ret = al_nand_err_report(nand, ret);
	if (ret)
		goto out;

	chip->legacy.cmdfunc(chip, NAND_CMD_RNDIN,
			     mtd->writesize + nand->ecc_offset, -1);

	cmd = AL_NAND_CMD_SEQ_ENTRY(AL_NAND_COMMAND_TYPE_WAIT_CYCLE_COUNT, 0);

	al_nand_tx_set_enable(&nand->nand_obj, 1);
	al_nand_wp_set_enable(&nand->nand_obj, 0);
	al_nand_cmd_single_execute(&nand->nand_obj, cmd);

	/* Hand the controller's ECC bytes to the device's OOB. */
	nand->data_out_pending = true;
	al_nand_send_byte_count_cmd(&nand->nand_obj,
				    AL_NAND_COMMAND_TYPE_SPARE_WRITE_COUNT,
				    nand->ecc_bytes);

	ret = al_nand_wait_cmd_fifo_empty(nand, "SPARE_WRITE",
					  nand->ecc_bytes);
	/* RNDIN's own FIFO drain is latched by cmd_ctrl(). */
	ret = al_nand_err_report(nand, ret);

out:
	al_nand_wp_set_enable(&nand->nand_obj, 1);
	al_nand_tx_set_enable(&nand->nand_obj, 0);
	al_nand_ecc_set_enabled(&nand->nand_obj, 0);

	if (ret)
		return ret;

	/* PAGEPROG + waitfunc: a PAGEPROG ready timeout is latched by
	 * cmd_ctrl() and reported by al_nand_waitfunc(); -EIO comes from
	 * NAND_STATUS_FAIL. Either makes a failed program visible to
	 * nandwrite's exit status. */
	return al_nand_err_report(nand, nand_prog_page_end_op(chip));
}

/*
 * Raw page and OOB hooks. The core defaults (nand_{read,write}_page_raw,
 * nand_{read,write}_oob_std) run the same read_buf()/write_buf() that latch
 * their failures but never look at the latch, so MTD_OPS_RAW access, OOB
 * writes and bad-block marking would succeed regardless. These check it, so
 * every path into the data FIFO is covered.
 */
static int al_nand_ecc_read_page_raw(struct nand_chip *chip, u8 *buf,
				     int oob_required, int page)
{
	return al_nand_err_report(
		to_al_nand(chip),
		nand_read_page_raw(chip, buf, oob_required, page));
}

static int al_nand_ecc_read_oob(struct nand_chip *chip, int page)
{
	return al_nand_err_report(to_al_nand(chip),
				  nand_read_oob_std(chip, page));
}

/*
 * Finish a program whose data phase is already in the chip: PAGEPROG and
 * waitfunc if ret is 0, else undo write_buf()'s TX enable/WP disable (PAGEPROG
 * would have done it) and do NOT program a half-loaded page.
 */
static int al_nand_prog_page_finish(struct nand_chip *chip, int ret)
{
	struct al_nand_data *nand = to_al_nand(chip);

	ret = al_nand_err_report(nand, ret);
	if (ret) {
		al_nand_wp_set_enable(&nand->nand_obj, 1);
		al_nand_tx_set_enable(&nand->nand_obj, 0);
		return ret;
	}

	return al_nand_err_report(nand, nand_prog_page_end_op(chip));
}

static int al_nand_ecc_write_page_raw(struct nand_chip *chip, const u8 *buf,
				      int oob_required, int page)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret;

	ret = nand_prog_page_begin_op(chip, page, 0, buf, mtd->writesize);
	if (!ret && oob_required)
		ret = nand_write_data_op(chip, chip->oob_poi, mtd->oobsize,
					 false);

	return al_nand_prog_page_finish(chip, ret);
}

/* Reached by bad-block marking (nand_block_markbad_lowlevel) and OOB writes. */
static int al_nand_ecc_write_oob(struct nand_chip *chip, int page)
{
	struct mtd_info *mtd = nand_to_mtd(chip);

	return al_nand_prog_page_finish(
		chip, nand_prog_page_begin_op(chip, page, mtd->writesize,
					      chip->oob_poi, mtd->oobsize));
}

/******************************************************************************/
/***************************** configuration **********************************/
/******************************************************************************/

static int al_nand_bch_bits_convert(unsigned int bits,
				    enum al_nand_ecc_bch_num_corr_bits *out)
{
	/* The HAL enum is ordered 4,8,12,...,40 in steps of 4. */
	if (bits < 4 || bits > 40 || bits % 4)
		return -EINVAL;

	*out = AL_NAND_ECC_BCH_NUM_CORR_BITS_4 + (bits - 4) / 4;

	return 0;
}

static int al_nand_page_size_convert(unsigned int bytes,
				     enum al_nand_device_page_size *out)
{
	switch (bytes) {
	case 2048:
		*out = AL_NAND_DEVICE_PAGE_SIZE_2K;
		break;
	case 4096:
		*out = AL_NAND_DEVICE_PAGE_SIZE_4K;
		break;
	case 8192:
		*out = AL_NAND_DEVICE_PAGE_SIZE_8K;
		break;
	case 16384:
		*out = AL_NAND_DEVICE_PAGE_SIZE_16K;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

/*
 * One data-out byte, for the core's SET FEATURES (nand_set_features_op() sends
 * its four parameter bytes through legacy.write_byte). The controller carries
 * the byte in the command entry itself (STATUS_WRITE); write_buf() cannot, as
 * it only moves whole 4-byte words.
 */
static void al_nand_write_byte(struct nand_chip *chip, u8 byte)
{
	struct al_nand_data *nand = to_al_nand(chip);

	al_nand_cmd_single_execute(
		&nand->nand_obj,
		AL_NAND_CMD_SEQ_ENTRY(AL_NAND_COMMAND_TYPE_STATUS_WRITE, byte));
	al_nand_err_set(nand,
			al_nand_wait_cmd_fifo_empty(nand, "STATUS_WRITE", byte));
}

/*
 * The core picks the ONFI SDR mode, sends SET FEATURES 0x01 to the device and
 * verifies it with GET FEATURES (nand_setup_interface()); this hook programs
 * the CONTROLLER to match. NAND_DATA_IFACE_CHECK_ONLY must not touch hardware.
 */
static int al_nand_setup_interface(struct nand_chip *chip, int chipnr,
				   const struct nand_interface_config *conf)
{
	struct al_nand_data *nand = to_al_nand(chip);
	int ret;

	/* max_mode < AL_NAND_ONFI_MODES, so mode indexes both tables below. */
	if (!nand_interface_is_sdr(conf) || conf->timings.mode > nand->max_mode)
		return -EOPNOTSUPP;

	if (chipnr == NAND_DATA_IFACE_CHECK_ONLY)
		return 0;

	/* Addressing RMN: 2903 - manual timing, see al_nand_timing_params_set(). */
	nand->dev_props.timingMode = AL_NAND_DEVICE_TIMING_MODE_MANUAL;
	ret = al_nand_timing_params_set(&nand->dev_props.timing,
					conf->timings.mode, nand->clk_khz);
	if (ret)
		return ret;

	ret = al_nand_dev_config(&nand->nand_obj, &nand->dev_props,
				 &nand->ecc_config);
	if (ret) {
		dev_err(nand->dev, "dev_config failed for timing mode %u\n",
			conf->timings.mode);
		return -EIO;
	}

	/* The controller now runs this mode: size the data-out bound from it. */
	nand->timing_mode = conf->timings.mode;
	nand->twc_ps = al_nand_onfi_twc_ns[conf->timings.mode] * 1000;

	return 0;
}

static void al_nand_max_mode_init(struct al_nand_data *nand)
{
	u32 dt;
	int m;

	if (max_timing_mode >= 0) {
		m = max_timing_mode;
		nand->max_mode_src = "max_timing_mode";
	} else if (!of_property_read_u32(nand->dev->of_node,
					 "max-onfi-timing-mode", &dt)) {
		m = dt > AL_NAND_ONFI_MODES ? AL_NAND_ONFI_MODES : dt;
		nand->max_mode_src = "dt";
	} else {
		m = AL_NAND_ONFI_MODES - 1;
		nand->max_mode_src = "none";
	}

	if (m >= AL_NAND_ONFI_MODES) {
		dev_warn(nand->dev, "timing mode cap %d (%s) above %d, clamped\n",
			 m, nand->max_mode_src, AL_NAND_ONFI_MODES - 1);
		m = AL_NAND_ONFI_MODES - 1;
	}
	nand->max_mode = m;
}

/* Page size and ECC algorithm from the chip; timing comes from setup_interface(). */
static int al_nand_onfi_config_set(struct nand_chip *chip)
{
	struct al_nand_data *nand = to_al_nand(chip);
	struct al_nand_dev_properties *props = &nand->dev_props;
	const struct nand_ecc_props *req;
	enum al_nand_device_page_size page_size;
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret;

	props->timingMode = AL_NAND_DEVICE_TIMING_MODE_MANUAL;

	props->num_col_cyc = chip->page_shift;
	props->num_row_cyc = chip->chip_shift;

	ret = al_nand_page_size_convert(mtd->writesize, &page_size);
	if (ret) {
		dev_err(nand->dev, "unsupported page size %u\n",
			mtd->writesize);
		return ret;
	}
	props->pageSize = page_size;

	req = nanddev_get_ecc_requirements(&chip->base);
	if (req->strength == 1) {
		nand->ecc_config.algorithm = AL_NAND_ECC_ALGORITHM_HAMMING;
	} else if (req->strength > 1) {
		nand->ecc_config.algorithm = AL_NAND_ECC_ALGORITHM_BCH;
		ret = al_nand_bch_bits_convert(
			req->strength, &nand->ecc_config.num_corr_bits);
		if (ret) {
			dev_err(nand->dev,
				"no BCH setting for strength %u\n",
				req->strength);
			return ret;
		}
	}

	return 0;
}

/*
 * Runs between nand_scan_ident() and nand_scan_tail() - exactly the window the
 * vendor driver did this work in, now that nand_scan() is one call.
 */
static int al_nand_attach_chip(struct nand_chip *chip)
{
	struct al_nand_extra_dev_properties *ext_props;
	struct al_nand_data *nand = to_al_nand(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	const struct nand_ecc_props *req;
	int ret;

	ext_props = &nand->ext_props;

	if (mtd->oobsize > AL_NAND_MAX_OOB_SIZE) {
		dev_err(nand->dev, "oobsize %u exceeds the %u byte buffer\n",
			mtd->oobsize, (unsigned int)AL_NAND_MAX_OOB_SIZE);
		return -EINVAL;
	}

	ret = al_nand_onfi_config_set(chip);
	if (ret)
		return ret;

	/* nand_scan_ident() has installed the core's nand_wait() by now; wrap
	 * it so the error latch is reported at the end of every PROGRAM/ERASE.
	 * The guard keeps a repeat attach from wrapping the wrapper. */
	if (WARN_ON(!chip->legacy.waitfunc))
		return -EINVAL;
	if (chip->legacy.waitfunc != al_nand_waitfunc) {
		nand->core_waitfunc = chip->legacy.waitfunc;
		chip->legacy.waitfunc = al_nand_waitfunc;
	}

	/* Ready/busy bound from the chip's OWN ONFI parameter page (us), at
	 * 1.25x the larger of tPROG/tBERS. A non-ONFI chip reports neither and
	 * keeps the floor. See AL_NAND_RDY_POLL_FLOOR_MS. */
	if (chip->parameters.onfi) {
		unsigned int worst_us = max(chip->parameters.onfi->tPROG,
					    chip->parameters.onfi->tBERS);
		unsigned int ms = DIV_ROUND_UP(worst_us * AL_NAND_RDY_MARGIN_NUM,
					       AL_NAND_RDY_MARGIN_DEN * 1000);

		nand->rdy_poll_ms = max(ms, (unsigned int)
					AL_NAND_RDY_POLL_FLOOR_MS);
		dev_info(nand->dev,
			 "onfi tPROG %u us, tBERS %u us -> ready bound %u ms\n",
			 chip->parameters.onfi->tPROG,
			 chip->parameters.onfi->tBERS, nand->rdy_poll_ms);
	}

	/* Program the final config first: the parity count below is read back
	 * from the HAL, which takes it from the config dev_config() stored. */
	ret = al_nand_dev_config(&nand->nand_obj, &nand->dev_props,
				 &nand->ecc_config);
	if (ret) {
		dev_err(nand->dev, "dev_config failed\n");
		return -EIO;
	}

	/* Parity starts at the spare-area offset the bootloader programmed - its
	 * layout, which must be matched exactly to read what it wrote. */
	if (nand->ecc_config.spareAreaOffset < ext_props->pageSize) {
		dev_err(nand->dev,
			"spare offset %u below page size %u\n",
			nand->ecc_config.spareAreaOffset, ext_props->pageSize);
		return -EINVAL;
	}
	nand->ecc_offset =
		nand->ecc_config.spareAreaOffset - ext_props->pageSize;

	req = nanddev_get_ecc_requirements(&chip->base);

	if (ext_props->eccIsEnabled) {
		unsigned int steps = mtd->writesize / nand->cw_size;

		/* The engine's parity count: per-codeword spare bytes (BCH: t x 15
		 * bits, rounded to 4 bytes) x codewords - the same number the HAL's
		 * own sequence generators send. Not oobsize - ecc_offset (#275). */
		nand->ecc_bytes =
			steps * al_nand_cw_spare_cnt_get(&nand->nand_obj);
		if (nand->ecc_offset + nand->ecc_bytes > mtd->oobsize) {
			dev_err(nand->dev,
				"ecc [%u, +%u) outside %u byte OOB\n",
				nand->ecc_offset, nand->ecc_bytes, mtd->oobsize);
			return -EINVAL;
		}

		chip->ecc.engine_type = NAND_ECC_ENGINE_TYPE_ON_HOST;
		chip->ecc.algo =
			nand->ecc_config.algorithm == AL_NAND_ECC_ALGORITHM_BCH ?
				NAND_ECC_ALGO_BCH : NAND_ECC_ALGO_HAMMING;
		chip->ecc.read_page = al_nand_ecc_read_page;
		chip->ecc.read_subpage = al_nand_ecc_read_subpage;
		chip->ecc.write_page = al_nand_ecc_write_page;
		chip->ecc.read_page_raw = al_nand_ecc_read_page_raw;
		chip->ecc.write_page_raw = al_nand_ecc_write_page_raw;
		chip->ecc.read_oob = al_nand_ecc_read_oob;
		chip->ecc.write_oob = al_nand_ecc_write_oob;
		chip->ecc.strength = req->strength;
		chip->ecc.size = nand->cw_size;
		chip->ecc.steps = steps;

		/* ecc.bytes is PER STEP in v7.3 (the vendor's eccbytes was the
		 * page total). Parity for codeword i sits in slot
		 * [ecc_offset + i * bytes, +bytes), so steps * bytes == total. */
		chip->ecc.bytes = nand->ecc_bytes / steps;
		chip->ecc.total = nand->ecc_bytes;
		mtd_set_ooblayout(mtd, &al_nand_ooblayout_ops);

		dev_info(nand->dev, "ecc: %u x %u parity bytes at oob %u\n",
			 steps, chip->ecc.bytes, nand->ecc_offset);
	} else {
		nand->ecc_bytes = 0;
		chip->ecc.engine_type = NAND_ECC_ENGINE_TYPE_NONE;
	}

	return 0;
}

static const struct nand_controller_ops al_nand_controller_ops = {
	.attach_chip = al_nand_attach_chip,
	.setup_interface = al_nand_setup_interface,
};

/******************************************************************************/
/********************************* debugfs ************************************/
/******************************************************************************/

/* inject_on: "reread" (default) or "any". */
static int al_nand_inject_on_set(struct al_nand_data *nand, const char *s)
{
	if (sysfs_streq(s, "reread"))
		nand->inject_any = false;
	else if (sysfs_streq(s, "any"))
		nand->inject_any = true;
	else
		return -EINVAL;

	return 0;
}

static ssize_t al_nand_inject_on_read(struct file *f, char __user *ubuf,
				      size_t len, loff_t *pos)
{
	struct al_nand_data *nand = f->private_data;
	const char *s = nand->inject_any ? "any\n" : "reread\n";

	return simple_read_from_buffer(ubuf, len, pos, s, strlen(s));
}

static ssize_t al_nand_inject_on_write(struct file *f, const char __user *ubuf,
				       size_t len, loff_t *pos)
{
	struct al_nand_data *nand = f->private_data;
	char s[16] = { 0 };
	int ret;

	if (len >= sizeof(s))
		return -EINVAL;
	if (copy_from_user(s, ubuf, len))
		return -EFAULT;

	ret = al_nand_inject_on_set(nand, s);

	return ret ? ret : len;
}

static const struct file_operations al_nand_inject_on_fops = {
	.open = simple_open,
	.read = al_nand_inject_on_read,
	.write = al_nand_inject_on_write,
	.llseek = default_llseek,
};

static int al_nand_timing_show(struct seq_file *s, void *unused)
{
	struct al_nand_data *nand = s->private;
	const struct onfi_params *onfi = nand->chip.parameters.onfi;

	seq_printf(s, "mode %u\n", nand->timing_mode);
	seq_printf(s, "tWC_ps %u\n", nand->twc_ps);
	seq_printf(s, "max_mode %u (%s)\n", nand->max_mode, nand->max_mode_src);
	seq_printf(s, "chip_modes 0x%x\n", onfi ? onfi->sdr_timing_modes : 0);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(al_nand_timing);

/* /sys/kernel/debug/al_nand/. Failure is not fatal: debugfs is diagnostics. */
static void al_nand_debugfs_init(struct al_nand_data *nand)
{
	struct dentry *d = debugfs_create_dir("al_nand", NULL);

	nand->debugfs = d;
	debugfs_create_atomic_t("inject_irq_timeout", 0600, d,
				&nand->inject_irq_timeout);
	debugfs_create_file("inject_on", 0600, d, nand,
			    &al_nand_inject_on_fops);
	debugfs_create_u32("inject_fired", 0400, d, &nand->inject_fired);
	debugfs_create_file("timing", 0400, d, nand, &al_nand_timing_fops);
}

/******************************************************************************/
/********************************** probe *************************************/
/******************************************************************************/

/* The HAL decodes the controller's NAND config out of the PBS syscon, which is
 * a separate DT node reached by compatible rather than by phandle. */
static void __iomem *al_nand_pbs_map(struct device *dev)
{
	struct device_node *np;
	void __iomem *base;

	np = of_find_compatible_node(NULL, NULL, "annapurna-labs,al-pbs");
	if (!np) {
		dev_err(dev, "no annapurna-labs,al-pbs node in the DT\n");
		return NULL;
	}

	base = of_iomap(np, 0);
	of_node_put(np);
	if (!base)
		dev_err(dev, "failed to map the pbs registers\n");

	return base;
}

static int al_nand_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct al_nand_data *nand;
	void __iomem *nand_base;
	struct nand_chip *chip;
	struct mtd_info *mtd;
	struct clk *clk;
	int ret;

	nand = devm_kzalloc(dev, sizeof(*nand), GFP_KERNEL);
	if (!nand)
		return -ENOMEM;

	nand->dev = dev;
	nand->cache_pos = -1;
	/* Floor until attach_chip() reads the chip's ONFI tPROG/tBERS; the
	 * pre-scan RESET below already needs a ready bound. */
	nand->rdy_poll_ms = AL_NAND_RDY_POLL_FLOOR_MS;
	nand->twc_ps = al_nand_onfi_twc_ns[0] * 1000;
	platform_set_drvdata(pdev, nand);

	nand_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(nand_base))
		return PTR_ERR(nand_base);

	nand->pbs_base = al_nand_pbs_map(dev);
	if (!nand->pbs_base)
		return -ENODEV;

	ret = al_nand_init(&nand->nand_obj, nand_base, NULL, 0);
	if (ret) {
		dev_err(dev, "al_nand_init failed\n");
		ret = -EIO;
		goto err_unmap_pbs;
	}

	/* al_hal_nand.h's documented init flow is select -> config_basic ->
	 * RESET -> READID. The vendor driver skipped select and RESET and got
	 * away with it on a controller the 4.1.37 bootloader had already left
	 * configured; we must not assume that. */
	al_nand_dev_select(&nand->nand_obj, 0);

	ret = al_nand_dev_config_basic(&nand->nand_obj);
	if (ret) {
		dev_err(dev, "dev_config_basic failed\n");
		ret = -EIO;
		goto err_terminate;
	}

	/* The bootloader leaves HW ECC ON. Leaving it on through READID feeds
	 * the ID bytes to the BCH engine, which returns them mangled - the
	 * 0xd0/0xad seen instead of Micron's 0x2c/0xd3. ECC is turned back on
	 * per-page by the read/write_page hooks. */
	al_nand_ecc_set_enabled(&nand->nand_obj, 0);

	/* NAND_CLK_CYCLES() converts the ONFI timings to controller clocks, so
	 * a guessed or zero rate silently mistimes every transfer. */
	clk = devm_clk_get(dev, NULL);
	if (IS_ERR(clk)) {
		ret = dev_err_probe(dev, PTR_ERR(clk), "no controller clock\n");
		goto err_terminate;
	}

	nand->clk_khz = clk_get_rate(clk) / 1000;
	if (!nand->clk_khz) {
		dev_err(dev, "controller clock reports 0 Hz\n");
		ret = -EINVAL;
		goto err_terminate;
	}

	nand->irq = platform_get_irq(pdev, 0);
	if (nand->irq < 0) {
		ret = nand->irq;
		goto err_terminate;
	}

	init_completion(&nand->complete);
	spin_lock_init(&nand->irq_lock);
	al_nand_irq_disarm(nand, 0xffff);

	ret = devm_request_irq(dev, nand->irq, al_nand_isr, IRQF_SHARED,
			       AL_NAND_NAME, nand);
	if (ret) {
		dev_err(dev, "failed to request irq %d: %d\n", nand->irq, ret);
		goto err_terminate;
	}

	chip = &nand->chip;
	mtd = nand_to_mtd(chip);
	mtd->dev.parent = dev;
	mtd->name = AL_NAND_NAME;

	nand_controller_init(&nand->controller);
	nand->controller.ops = &al_nand_controller_ops;
	chip->controller = &nand->controller;

	nand_set_flash_node(chip, dev->of_node);

	chip->options = NAND_NO_SUBPAGE_WRITE;
	chip->legacy.cmd_ctrl = al_nand_cmd_ctrl;
	chip->legacy.read_byte = al_nand_read_byte;
	chip->legacy.read_buf = al_nand_read_buf;
	chip->legacy.write_byte = al_nand_write_byte;
	chip->legacy.write_buf = al_nand_write_buf;
	chip->legacy.dev_ready = al_nand_dev_ready;
	chip->legacy.select_chip = al_nand_select_chip;

	/* Must precede nand_scan(), not be deferred to attach_chip(): ident
	 * reads the chip ID through read_buf(), which sizes its transfers from
	 * cw_size, and cw_size comes from ecc_config.messageSize. */
	ret = al_nand_properties_decode(nand->pbs_base, &nand->dev_props,
					&nand->ecc_config, &nand->ext_props);
	if (ret) {
		dev_err(dev, "nand_properties_decode failed\n");
		ret = -EIO;
		goto err_terminate;
	}

	nand->cw_size = 512 << nand->ecc_config.messageSize;
	chip->ecc.size = nand->cw_size;

	/* The bootloader's layout, which reads must match exactly. Logged
	 * because a silently-wrong decode shows up as a garbled chip ID. */
	dev_info(dev,
		 "pbs config: cw %u, ecc %s, spare off %d, page %u, algo %d\n",
		 nand->cw_size,
		 nand->ext_props.eccIsEnabled ? "on" : "off",
		 nand->ecc_config.spareAreaOffset, nand->ext_props.pageSize,
		 nand->ecc_config.algorithm);

	/*
	 * Apply the decoded device config BEFORE nand_scan(), not only in
	 * attach_chip(). al_nand_dev_config_basic() configures from a ZEROED
	 * dev_properties, which leaves sdr_timing_params_0/1 at 0 - no setup,
	 * hold or pulse width on the NAND bus at all. Verified on the box:
	 * both registers read 0x0 and every READID returned the same
	 * `d0 ad d0 ba` regardless of address, ~800 ms per 4-byte read.
	 *
	 * The vendor driver has the same gap and gets away with it because the
	 * 4.1.37 bootloader left working timings in the registers. awto-uboot
	 * does not touch them, so we must program them ourselves - "our U-Boot
	 * does all init itself; chainload pre-state is a crutch".
	 *
	 * Timing mode comes from the device's own ONFI data, which needs the
	 * chip talking first, so attach_chip() still re-runs dev_config with
	 * the ONFI-chosen mode. This pass only has to be good enough to read
	 * the ID, and the PBS-decoded timing set is the bootloader's own.
	 */
	/* The PBS carries timing SET 0 with the manual fields zero, so the
	 * mode-0 ONFI values have to be filled in from the table. Mode 0 is
	 * the slowest and every ONFI device supports it, which is what makes
	 * it the right choice before the device has been identified. */
	nand->dev_props.timingMode = AL_NAND_DEVICE_TIMING_MODE_MANUAL;
	ret = al_nand_timing_params_set(&nand->dev_props.timing, 0,
					nand->clk_khz);
	if (ret)
		goto err_terminate;

	ret = al_nand_dev_config(&nand->nand_obj, &nand->dev_props,
				 &nand->ecc_config);
	if (ret) {
		dev_err(dev, "pre-scan dev_config failed\n");
		ret = -EIO;
		goto err_terminate;
	}

	/* dev_config re-enables HW ECC from ecc_config; READID must not go
	 * through the BCH engine. Re-enabled per page by the ecc hooks. */
	al_nand_ecc_set_enabled(&nand->nand_obj, 0);

	/* RESET before the first READID, per al_hal_nand.h's init flow: the
	 * device may be mid-operation from the bootloader's last access. */
	al_nand_cmd_single_execute(
		&nand->nand_obj,
		AL_NAND_CMD_SEQ_ENTRY(AL_NAND_COMMAND_TYPE_CMD,
				      NAND_CMD_RESET));
	al_nand_cmd_single_execute(
		&nand->nand_obj,
		AL_NAND_CMD_SEQ_ENTRY(AL_NAND_COMMAND_TYPE_WAIT_FOR_READY, 0));

	/* tRST, not FIFO drain - the WAIT_FOR_READY entry retires on the
	 * device, and tRST after a PROGRAM is on the order of tPROG. */
	ret = al_nand_wait_dev_ready(nand, "RESET");
	if (ret)
		goto err_terminate;

	al_nand_max_mode_init(nand);

	/* One CS wired on this board. */
	ret = nand_scan(chip, 1);
	if (ret) {
		dev_err(dev, "nand_scan failed: %d\n", ret);
		goto err_terminate;
	}

	/*
	 * The scan reads the ID, the ONFI page and every block's bad-block
	 * marker through the latching callbacks, none of which report here. A
	 * poisoned read of 0xff is a GOOD marker, so a latched error means the
	 * bad-block table may be wrong: do not register a device built on it.
	 */
	ret = al_nand_err_report(nand, 0);
	if (ret) {
		dev_err(dev, "error during nand_scan: %d, not registering\n",
			ret);
		goto err_cleanup;
	}

	ret = mtd_device_register(mtd, NULL, 0);
	if (ret) {
		dev_err(dev, "mtd_device_register failed: %d\n", ret);
		goto err_cleanup;
	}

	dev_info(dev, "Annapurna Labs NAND: %llu MiB, page %u, oob %u, erase %u\n",
		 mtd->size >> 20, mtd->writesize, mtd->oobsize, mtd->erasesize);
	dev_info(dev, "ONFI SDR mode %u, tWC %u ns (cap %u from %s, chip modes 0x%x)\n",
		 nand->timing_mode, nand->twc_ps / 1000, nand->max_mode,
		 nand->max_mode_src, chip->parameters.onfi ?
		 chip->parameters.onfi->sdr_timing_modes : 0);

	al_nand_debugfs_init(nand);

	return 0;

err_cleanup:
	nand_cleanup(chip);
err_terminate:
	al_nand_terminate(&nand->nand_obj);
err_unmap_pbs:
	iounmap(nand->pbs_base);

	return ret;
}

static void al_nand_remove(struct platform_device *pdev)
{
	struct al_nand_data *nand = platform_get_drvdata(pdev);

	debugfs_remove_recursive(nand->debugfs);
	WARN_ON(mtd_device_unregister(nand_to_mtd(&nand->chip)));
	nand_cleanup(&nand->chip);
	al_nand_terminate(&nand->nand_obj);
	iounmap(nand->pbs_base);
}

static const struct of_device_id al_nand_match[] = {
	{ .compatible = "annapurna-labs,al-nand" },
	{}
};
MODULE_DEVICE_TABLE(of, al_nand_match);

static struct platform_driver al_nand_driver = {
	.driver = {
		.name = AL_NAND_NAME,
		.of_match_table = al_nand_match,
	},
	.probe = al_nand_probe,
	.remove = al_nand_remove,
};
module_platform_driver(al_nand_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Annapurna Labs");
MODULE_AUTHOR("Daniel Tyrrell <dan@awto.au>");
MODULE_DESCRIPTION("Annapurna Labs Alpine NAND controller driver");
