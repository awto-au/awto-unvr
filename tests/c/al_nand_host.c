// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Awto / Daniel Tyrrell
/* Host harness for modules/al_nand (built by tests/test_al_nand.py).
 *
 * The REAL al_nand_main.c is #included below and linked against the REAL HAL
 * (al_hal_nand.c, unmodified). Fake: the kernel (tests/c/kshim/kshim_nand.h),
 * the registers (a controller model reacting to the command-FIFO writes), and
 * the rawnand core, whose exec_op helpers are rebuilt from the v7.4 tree with
 * the source line quoted. The device model is a busy timer: ERASE2 holds the
 * device busy for tBERS, PAGEPROG for tPROG, and a WAIT_FOR_READY entry (or,
 * per scenario, a CMD entry) retires only once it is ready.
 *
 * One virtual microsecond clock (k_now_us) is advanced by every wait, so a
 * bound that is too short or too long shows up as a number, not a hang.
 * Tests are selected by argv[1]; each prints PASS/FAIL lines.
 */
#include "al_nand_main.c"
#include "al_hal_nand_regs.h"

/* ------------------------------------------------------------ kshim ---- */
int k_warn_count, k_err_count;
static int k_locks_held;
unsigned long long k_now_us;
struct nand_ecc_props k_ecc_req = { .strength = 8, .step_size = 512 };
static int quiet;

void k_log(const char *lvl, const char *fmt, ...)
{
	va_list ap;

	if (quiet)
		return;
	fprintf(stderr, "[%s] ", lvl);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

void k_spin_lock(spinlock_t *l)
{
	if (l->held) {
		k_log("BUG", "spin_lock: already held (self-deadlock)");
		abort();
	}
	l->held = 1;
	k_locks_held++;
}

void k_spin_unlock(spinlock_t *l)
{
	if (!l->held) {
		k_log("BUG", "spin_unlock: not held");
		abort();
	}
	l->held = 0;
	k_locks_held--;
}

int k_spin_held(spinlock_t *l) { return l->held; }

/* ------------------------------------------------- controller model ---- */
#define REGS_SIZE 0x202000
#define PBS_SIZE 0x10000
#define OFF_DATA 0x000000
#define OFF_CMD 0x100000
#define OFF_CTRL 0x201000
#define REG(name) (OFF_CTRL + offsetof(struct al_nand_regs, name))

#define T_BERS_US 10000ULL /* MT29F8G08 ONFI parameter page, docs/nand-study.md */
#define T_PROG_US 600ULL
#define T_ENTRY_US 1ULL /* one FIFO entry, well under the 64 us bound */
#define FOREVER_US (1ULL << 40)

enum stall { STALL_NONE, STALL_STATUS_CMD, STALL_ERASE2_CMD };

static struct {
	uint8_t regs[REGS_SIZE];
	uint8_t pbs[PBS_SIZE];

	/* scenario */
	enum stall stall;
	int stuck_addr; /* an ADDRESS entry never retires (idle device) */
	int fail_reads_from; /* page reads numbered >= this deliver no data */
	int latch_uncorr_on_read; /* page read N sets UNCORR_ERR; 0 = never */
	uint8_t page_data_byte;
	uint8_t oob_byte;
	uint8_t status_fail;

	/* device / FIFO */
	unsigned long long busy_until_us;
	unsigned long long fifo_retire_us;
	unsigned int latched;
	unsigned int page_reads;
	int count_phase;
	unsigned int count_lo;
	unsigned int col;
	int addr_idx;
	int last_cmd;
	uint8_t features[256];
	uint8_t feat_addr;
	int feat_bytes;

	/* data FIFO */
	uint8_t rdq[8192];
	unsigned int rd_head, rd_tail;

	/* logs */
	uint32_t cmd_log[256];
	int ncmd;
	int data_requests;

	/* nfc_int_en accounting: every write must be under some spinlock */
	int int_en_writes, int_en_unlocked, isr_calls;
	unsigned int read_delay_us; /* BUF_RDRDY rises this long after the request */
	unsigned long long data_ready_at_us;

	/* data-out: each byte written (data or spare) takes wr_ns_per_byte on
	 * the device bus; the FIFO cannot drain, and BUF_WRRDY stays low while
	 * more than one codeword is still to be clocked out. 0 = instant. */
	unsigned int wr_ns_per_byte;
	unsigned long long wr_busy_until_ns;
	int spare_phase;
	unsigned int spare_lo;
	unsigned int spare_write_count; /* last SPARE_WRITE_COUNT seen */
} ctl;

#define MODEL_CW_BYTES 512

static irqreturn_t (*k_irq_handler)(int, void *);
static void *k_irq_dev;
static struct device_node fake_np;
static struct clk fake_clk = { .rate = 500000000 };
static int k_clk_err;
static int k_irq_ret = 5;
static int k_dt_max_mode = 1; /* the board DT's max-onfi-timing-mode; -1 = absent */

static void data_out(unsigned int bytes)
{
	unsigned long long now_ns = k_now_us * 1000;

	if (ctl.wr_busy_until_ns < now_ns)
		ctl.wr_busy_until_ns = now_ns;
	ctl.wr_busy_until_ns += (unsigned long long)bytes * ctl.wr_ns_per_byte;
}

static unsigned int stat_now(void)
{
	unsigned int s = ctl.latched;
	unsigned long long now_ns = k_now_us * 1000;

	if (k_now_us >= ctl.fifo_retire_us && now_ns >= ctl.wr_busy_until_ns)
		s |= AL_NAND_INTR_STATUS_CMD_BUF_EMPTY;
	if (ctl.rd_head != ctl.rd_tail && k_now_us >= ctl.data_ready_at_us)
		s |= AL_NAND_INTR_STATUS_BUF_RDRDY;
	if (ctl.wr_busy_until_ns <=
	    now_ns + (unsigned long long)MODEL_CW_BYTES * ctl.wr_ns_per_byte)
		s |= AL_NAND_INTR_STATUS_BUF_WRRDY;
	return s;
}

static void retire_after(unsigned long long t)
{
	if (ctl.fifo_retire_us < k_now_us)
		ctl.fifo_retire_us = k_now_us;
	ctl.fifo_retire_us += T_ENTRY_US;
	if (t > ctl.fifo_retire_us)
		ctl.fifo_retire_us = t;
}

static void rd_fill(unsigned int n)
{
	unsigned int i;

	ctl.data_requests++;
	ctl.data_ready_at_us = k_now_us + ctl.read_delay_us;
	if (ctl.fail_reads_from && ctl.page_reads >= (unsigned int)ctl.fail_reads_from)
		return; /* BUF_RDRDY never rises: the irq wait times out */

	for (i = 0; i < n; i++) {
		uint8_t b = 0xff;

		switch (ctl.last_cmd) {
		case NAND_CMD_STATUS: {
			int ready = k_now_us >= ctl.busy_until_us;

			b = 0x80 | (ready ? NAND_STATUS_READY : 0) |
			    (ctl.status_fail ? NAND_STATUS_FAIL : 0);
			break;
		}
		case NAND_CMD_READID: {
			static const uint8_t id[] = { 0x2c, 0xd3, 0xd1, 0x95 };

			b = i < sizeof(id) ? id[i] : 0;
			break;
		}
		case NAND_CMD_GET_FEATURES:
			b = i == 0 ? ctl.features[ctl.feat_addr] : 0;
			break;
		default: /* page / OOB data */
			b = (ctl.col + i) < 4096 ? ctl.page_data_byte : ctl.oob_byte;
			break;
		}
		ctl.rdq[ctl.rd_tail++ % sizeof(ctl.rdq)] = b;
	}
	if (ctl.last_cmd != NAND_CMD_STATUS && ctl.last_cmd != NAND_CMD_READID &&
	    ctl.last_cmd != NAND_CMD_GET_FEATURES)
		ctl.col += n;
}

static void cmd_entry(uint32_t e)
{
	unsigned int type = e >> 8, arg = e & 0xff;

	if (ctl.ncmd < (int)ARRAY_SIZE(ctl.cmd_log))
		ctl.cmd_log[ctl.ncmd++] = e;

	switch (type) {
	case AL_NAND_COMMAND_TYPE_CMD:
		ctl.last_cmd = arg;
		ctl.addr_idx = 0;
		retire_after(0);
		if (arg == NAND_CMD_ERASE2)
			ctl.busy_until_us = k_now_us + T_BERS_US;
		else if (arg == NAND_CMD_PAGEPROG)
			ctl.busy_until_us = k_now_us + T_PROG_US;
		else if (arg == NAND_CMD_READSTART) {
			ctl.page_reads++;
			if (ctl.latch_uncorr_on_read &&
			    ctl.page_reads == (unsigned int)ctl.latch_uncorr_on_read)
				ctl.latched |= AL_NAND_INTR_STATUS_UNCORR_ERROR;
		}
		if (ctl.stall == STALL_STATUS_CMD && arg == NAND_CMD_STATUS)
			retire_after(ctl.busy_until_us);
		if (ctl.stall == STALL_ERASE2_CMD && arg == NAND_CMD_ERASE2)
			retire_after(ctl.busy_until_us);
		break;
	case AL_NAND_COMMAND_TYPE_ADDRESS:
		retire_after(ctl.stuck_addr ? FOREVER_US : 0);
		if (ctl.last_cmd == NAND_CMD_SET_FEATURES && ctl.addr_idx == 0)
			ctl.feat_addr = arg, ctl.feat_bytes = 0;
		if (ctl.last_cmd == NAND_CMD_GET_FEATURES && ctl.addr_idx == 0)
			ctl.feat_addr = arg;
		if ((ctl.last_cmd == NAND_CMD_READ0 || ctl.last_cmd == NAND_CMD_RNDOUT) &&
		    ctl.addr_idx < 2) {
			if (ctl.addr_idx == 0)
				ctl.col = arg;
			else
				ctl.col |= arg << 8;
		}
		ctl.addr_idx++;
		break;
	case AL_NAND_COMMAND_TYPE_WAIT_FOR_READY:
		retire_after(ctl.busy_until_us);
		break;
	case AL_NAND_COMMAND_TYPE_DATA_READ_COUNT:
		retire_after(0);
		if (!ctl.count_phase) {
			ctl.count_lo = arg;
			ctl.count_phase = 1;
		} else {
			ctl.count_phase = 0;
			rd_fill(ctl.count_lo | (arg << 8));
		}
		break;
	case AL_NAND_COMMAND_TYPE_SPARE_WRITE_COUNT:
		retire_after(0);
		if (!ctl.spare_phase) {
			ctl.spare_lo = arg;
			ctl.spare_phase = 1;
		} else {
			ctl.spare_phase = 0;
			ctl.spare_write_count = ctl.spare_lo | (arg << 8);
			data_out(ctl.spare_write_count);
		}
		break;
	case AL_NAND_COMMAND_TYPE_STATUS_WRITE:
		retire_after(0);
		if (ctl.last_cmd == NAND_CMD_SET_FEATURES && ctl.feat_bytes < 4) {
			if (ctl.feat_bytes == 0)
				ctl.features[ctl.feat_addr] = arg;
			ctl.feat_bytes++;
		}
		break;
	default:
		retire_after(0);
		break;
	}
}

uint32_t host_nand_rd32(volatile void *a)
{
	unsigned long off = (uint8_t *)a - ctl.regs;
	uint32_t v;

	if (off >= REGS_SIZE)
		return *(volatile uint32_t *)a; /* PBS or caller memory */
	if (off == OFF_DATA) {
		v = 0;
		for (int i = 0; i < 4 && ctl.rd_head != ctl.rd_tail; i++)
			v |= (uint32_t)ctl.rdq[ctl.rd_head++ % sizeof(ctl.rdq)] << (8 * i);
		return v;
	}
	if (off == REG(nfc_int_stat))
		return stat_now();
	if (off == REG(rdy_busy_status_reg))
		return k_now_us >= ctl.busy_until_us ? 1 : 0;
	return *(volatile uint32_t *)a;
}

void host_nand_wr32(volatile void *a, uint32_t v)
{
	unsigned long off = (uint8_t *)a - ctl.regs;

	if (off >= REGS_SIZE) {
		*(volatile uint32_t *)a = v;
		return;
	}
	if (off == OFF_CMD || off == REG(command_buffer_reg)) {
		cmd_entry(v);
		return;
	}
	if (off == OFF_DATA) {
		data_out(4);
		return;
	}
	if (off == REG(nfc_int_stat)) {
		ctl.latched &= ~v; /* write-1-to-clear */
		return;
	}
	if (off == REG(nfc_int_en)) {
		ctl.int_en_writes++;
		if (!k_locks_held)
			ctl.int_en_unlocked++;
	}
	*(volatile uint32_t *)a = v;
}

static void fire_irq_if_pending(void)
{
	uint32_t en = *(uint32_t *)(ctl.regs + REG(nfc_int_en));

	if (k_irq_handler && (stat_now() & en)) {
		ctl.isr_calls++;
		k_irq_handler(k_irq_ret, k_irq_dev);
	}
}

void udelay(unsigned long us) { k_now_us += us; }
void cond_resched(void) { k_now_us += 50; }
void complete(struct completion *c) { c->done++; }

unsigned long wait_for_completion_timeout(struct completion *c, unsigned long j)
{
	/* sleep until the data arrives (if sooner), then take the interrupt */
	if (ctl.data_ready_at_us > k_now_us &&
	    ctl.data_ready_at_us - k_now_us < (unsigned long long)j * 1000)
		k_now_us = ctl.data_ready_at_us;
	if (!(stat_now() & AL_NAND_INTR_STATUS_BUF_WRRDY)) /* buffer space frees */
		k_now_us = (ctl.wr_busy_until_ns -
			    (unsigned long long)MODEL_CW_BYTES * ctl.wr_ns_per_byte +
			    999) / 1000;
	fire_irq_if_pending(); /* the interrupt the controller would raise */
	if (c->done) {
		c->done--;
		return j ? j : 1;
	}
	k_now_us += (unsigned long long)j * 1000;
	return 0;
}

/* ------------------------------------------------- platform fakes ---- */
void *devm_kzalloc(struct device *dev, size_t size, gfp_t gfp) { return calloc(1, size); }
void __iomem *devm_platform_ioremap_resource(struct platform_device *p, unsigned int i) { return ctl.regs; }
void iounmap(void __iomem *a) { }
struct device_node *of_find_compatible_node(struct device_node *from, const char *type, const char *compat) { return &fake_np; }
void __iomem *of_iomap(struct device_node *np, int index) { return ctl.pbs; }
void of_node_put(struct device_node *np) { }
int of_property_read_u32(const struct device_node *np, const char *name, u32 *out)
{
	if (strcmp(name, "max-onfi-timing-mode") || k_dt_max_mode < 0)
		return -EINVAL;
	*out = k_dt_max_mode;
	return 0;
}
struct clk *devm_clk_get(struct device *dev, const char *id) { return k_clk_err ? ERR_PTR(k_clk_err) : &fake_clk; }
unsigned long clk_get_rate(struct clk *clk) { return clk->rate; }
int platform_get_irq(struct platform_device *p, unsigned int i) { return k_irq_ret; }
int devm_request_irq(struct device *dev, unsigned int irq,
		     irqreturn_t (*handler)(int, void *), unsigned long flags,
		     const char *name, void *dev_id)
{
	k_irq_handler = handler;
	k_irq_dev = dev_id;
	return 0;
}
int mtd_device_register(struct mtd_info *m, const void *parts, int n) { return 0; }
int mtd_device_unregister(struct mtd_info *m) { return 0; }
void nand_controller_init(struct nand_controller *c) { c->ops = NULL; }
void nand_set_flash_node(struct nand_chip *chip, struct device_node *np) { }
void nand_cleanup(struct nand_chip *chip) { }

/* debugfs: a flat registry the tests look entries up in */
static struct dfs_entry {
	char name[32];
	void *data;
	const struct file_operations *fops;
} dfs[16];
static int ndfs;
static int dfs_dir_token;

static void dfs_add(const char *name, void *data, const struct file_operations *fops)
{
	if (ndfs < (int)ARRAY_SIZE(dfs)) {
		snprintf(dfs[ndfs].name, sizeof(dfs[ndfs].name), "%s", name);
		dfs[ndfs].data = data;
		dfs[ndfs].fops = fops;
		ndfs++;
	}
}

static struct dfs_entry *dfs_find(const char *name)
{
	for (int i = 0; i < ndfs; i++)
		if (!strcmp(dfs[i].name, name))
			return &dfs[i];
	return NULL;
}

struct dentry *debugfs_create_dir(const char *name, struct dentry *parent)
{
	ndfs = 0;
	return (struct dentry *)&dfs_dir_token;
}
struct dentry *debugfs_create_file(const char *name, umode_t mode, struct dentry *parent,
				   void *data, const struct file_operations *fops)
{
	dfs_add(name, data, fops);
	return (struct dentry *)&dfs_dir_token;
}
void debugfs_create_atomic_t(const char *name, umode_t mode, struct dentry *parent, atomic_t *v)
{
	dfs_add(name, v, NULL);
}
void debugfs_create_u32(const char *name, umode_t mode, struct dentry *parent, u32 *v)
{
	dfs_add(name, v, NULL);
}
void debugfs_remove_recursive(struct dentry *d) { ndfs = 0; }
int simple_open(struct inode *i, struct file *f) { return 0; }
loff_t default_llseek(struct file *f, loff_t off, int whence) { return off; }
ssize_t simple_read_from_buffer(void *to, size_t count, loff_t *ppos,
				const void *from, size_t available)
{
	size_t n;

	if (*ppos >= (loff_t)available)
		return 0;
	n = min(count, available - (size_t)*ppos);
	memcpy(to, (const char *)from + *ppos, n);
	*ppos += n;
	return n;
}

/* ------------------------------------------- rawnand core (exec_op) ---- */
/* The core's helpers build an instruction list and hand it to
 * controller->ops->exec_op(); instruction layouts follow nand_base.c
 * (nand_lp_exec_read_page_op, nand_prog_page_begin/end_op, nand_erase_op,
 * nand_change_{read,write}_column_op, nand_status_op). Timeouts are the
 * model's tR / tPROG / tBERS rounded up to ms, as the core derives them from
 * the ONFI parameter page. */
#define TIMEOUT_TR_MS 1
#define TIMEOUT_TPROG_MS 1
#define TIMEOUT_TBERS_MS 13
#define TIMEOUT_TRST_MS 5

static int fake_exec(struct nand_chip *chip, const struct nand_op_instr *instrs,
		     unsigned int n)
{
	struct nand_operation op = { .cs = 0, .instrs = instrs, .ninstrs = n };

	return chip->controller->ops->exec_op(chip, &op, false);
}

static void fill_cols(u8 *a, unsigned int col)
{
	a[0] = col;
	a[1] = col >> 8;
}

static void fill_rows(u8 *a, unsigned int page)
{
	a[0] = page;
	a[1] = page >> 8;
	a[2] = page >> 16;
}

/* nand_status_op(), nand_base.c:1880. */
int nand_status_op(struct nand_chip *chip, u8 *status)
{
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_STATUS, 0),
		NAND_OP_8BIT_DATA_IN(1, status, 0),
	};

	return fake_exec(chip, instrs, status ? 2 : 1);
}

static int fake_status_check(struct nand_chip *chip)
{
	u8 status = 0;
	int ret = nand_status_op(chip, &status);

	if (ret)
		return ret;
	return (status & NAND_STATUS_FAIL) ? -EIO : 0;
}

/* nand_reset_op(), nand_base.c:1258. */
static int fake_reset_op(struct nand_chip *chip)
{
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_RESET, 0),
		NAND_OP_WAIT_RDY(TIMEOUT_TRST_MS, 0),
	};

	return fake_exec(chip, instrs, 2);
}

/* nand_erase_op(), nand_base.c:1941. */
int nand_erase_op(struct nand_chip *chip, unsigned int eraseblock)
{
	unsigned int page = eraseblock << (18 - chip->page_shift);
	u8 rows[3];
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_ERASE1, 0),
		NAND_OP_ADDR(3, rows, 0),
		NAND_OP_CMD(NAND_CMD_ERASE2, 0),
		NAND_OP_WAIT_RDY(TIMEOUT_TBERS_MS, 0),
	};
	int ret;

	fill_rows(rows, page);
	ret = fake_exec(chip, instrs, 4);
	if (ret)
		return ret;
	return fake_status_check(chip);
}

/* nand_read_page_op() large-page exec branch, nand_base.c:1170-1216. */
int nand_read_page_op(struct nand_chip *chip, unsigned int page, unsigned int off,
		      void *buf, unsigned int len)
{
	u8 addrs[5];
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_READ0, 0),
		NAND_OP_ADDR(5, addrs, 0),
		NAND_OP_CMD(NAND_CMD_READSTART, 0),
		NAND_OP_WAIT_RDY(TIMEOUT_TR_MS, 0),
		NAND_OP_DATA_IN(len, buf, 0),
	};

	fill_cols(addrs, off);
	fill_rows(addrs + 2, page);
	return fake_exec(chip, instrs, len ? 5 : 4);
}

int nand_read_oob_op(struct nand_chip *chip, unsigned int page, unsigned int off,
		     void *buf, unsigned int len)
{
	return nand_read_page_op(chip, page, chip->mtd.writesize + off, buf, len);
}

/* nand_change_read_column_op(), nand_base.c:1584. */
int nand_change_read_column_op(struct nand_chip *chip, unsigned int off, void *buf,
			       unsigned int len, bool force_8bit)
{
	u8 addrs[2];
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_RNDOUT, 0),
		NAND_OP_ADDR(2, addrs, 0),
		NAND_OP_CMD(NAND_CMD_RNDOUTSTART, 0),
		NAND_OP_DATA_IN(len, buf, 0),
	};

	fill_cols(addrs, off);
	instrs[3].ctx.data.force_8bit = force_8bit;
	return fake_exec(chip, instrs, 4);
}

/* nand_prog_page_begin_op(), nand_base.c:1622. */
int nand_prog_page_begin_op(struct nand_chip *chip, unsigned int page,
			    unsigned int off, const void *buf, unsigned int len)
{
	u8 addrs[5];
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_SEQIN, 0),
		NAND_OP_ADDR(5, addrs, 0),
		NAND_OP_DATA_OUT(len, buf, 0),
	};

	fill_cols(addrs, off);
	fill_rows(addrs + 2, page);
	return fake_exec(chip, instrs, len ? 3 : 2);
}

/* nand_prog_page_end_op(), nand_base.c:1700. */
int nand_prog_page_end_op(struct nand_chip *chip)
{
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_PAGEPROG, 0),
		NAND_OP_WAIT_RDY(TIMEOUT_TPROG_MS, 0),
	};
	int ret = fake_exec(chip, instrs, 2);

	if (ret)
		return ret;
	return fake_status_check(chip);
}

/* nand_change_write_column_op(), nand_base.c:1751. */
int nand_change_write_column_op(struct nand_chip *chip, unsigned int off,
				const void *buf, unsigned int len, bool force_8bit)
{
	u8 addrs[2];
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_RNDIN, 0),
		NAND_OP_ADDR(2, addrs, 0),
		NAND_OP_DATA_OUT(len, buf, 0),
	};

	fill_cols(addrs, off);
	instrs[2].ctx.data.force_8bit = force_8bit;
	return fake_exec(chip, instrs, len ? 3 : 2);
}

int nand_write_data_op(struct nand_chip *chip, const void *buf, unsigned int len,
		       bool force_8bit)
{
	struct nand_op_instr instrs[] = { NAND_OP_DATA_OUT(len, buf, 0) };

	instrs[0].ctx.data.force_8bit = force_8bit;
	return fake_exec(chip, instrs, 1);
}

static int fake_read_data_op(struct nand_chip *chip, void *buf, unsigned int len,
			     bool force_8bit)
{
	struct nand_op_instr instrs[] = { NAND_OP_DATA_IN(len, buf, 0) };

	instrs[0].ctx.data.force_8bit = force_8bit;
	return fake_exec(chip, instrs, 1);
}

/* nand_readid_op(), nand_base.c:1806. */
static int fake_readid_op(struct nand_chip *chip, u8 addr, void *buf, unsigned int len)
{
	struct nand_op_instr instrs[] = {
		NAND_OP_CMD(NAND_CMD_READID, 0),
		NAND_OP_ADDR(1, &addr, 0),
		NAND_OP_8BIT_DATA_IN(len, buf, 0),
	};

	return fake_exec(chip, instrs, 3);
}

/* nand_read_page_raw() / nand_write_page_raw() / oob_std, nand_base.c:3548-3680. */
int nand_read_page_raw(struct nand_chip *chip, u8 *buf, int oob_required, int page)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret = nand_read_page_op(chip, page, 0, buf, mtd->writesize);

	if (ret)
		return ret;
	if (oob_required)
		ret = fake_read_data_op(chip, chip->oob_poi, mtd->oobsize, false);
	return ret;
}

int nand_write_page_raw(struct nand_chip *chip, const u8 *buf, int oob_required, int page)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret = nand_prog_page_begin_op(chip, page, 0, buf, mtd->writesize);

	if (!ret && oob_required)
		ret = nand_write_data_op(chip, chip->oob_poi, mtd->oobsize, false);
	if (ret)
		return ret;
	return nand_prog_page_end_op(chip);
}

int nand_read_oob_std(struct nand_chip *chip, int page)
{
	struct mtd_info *mtd = nand_to_mtd(chip);

	return nand_read_oob_op(chip, page, 0, chip->oob_poi, mtd->oobsize);
}

int nand_write_oob_std(struct nand_chip *chip, int page)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret = nand_prog_page_begin_op(chip, page, mtd->writesize, chip->oob_poi,
					  mtd->oobsize);

	if (ret)
		return ret;
	return nand_prog_page_end_op(chip);
}

/* nand_check_erased_buf / nand_check_erased_ecc_chunk, drivers/mtd/nand/core.c:
 * a plain bit-count rewrite of the same contract (returns the number of
 * zero bits if <= threshold, else -EBADMSG; fills with 0xff on success). */
static int check_erased_buf(const void *buf, int len, int thresh)
{
	const unsigned char *b = buf;
	int flips = 0;

	for (; len > 0; len--, b++) {
		flips += 8 - __builtin_popcount(*b);
		if (flips > thresh)
			return -EBADMSG;
	}
	return flips;
}

int nand_check_erased_ecc_chunk(void *data, int datalen, void *ecc, int ecclen,
				void *extraoob, int extraooblen, int thresh)
{
	int d = check_erased_buf(data, datalen, thresh), e, x;

	if (d < 0)
		return d;
	thresh -= d;
	e = check_erased_buf(ecc, ecclen, thresh);
	if (e < 0)
		return e;
	thresh -= e;
	x = check_erased_buf(extraoob, extraooblen, thresh);
	if (x < 0)
		return x;
	if (d)
		memset(data, 0xff, datalen);
	if (e)
		memset(ecc, 0xff, ecclen);
	return d + e + x;
}

static int fls_(unsigned int v) { return v ? 32 - __builtin_clz(v) : 0; }

/* ------------------------------------------------------- the scan ---- */
/* sdr_timing_modes 0x1f: modes 0-4, as the MT29F8G08 reports */
static struct onfi_params fake_onfi = { .tPROG = 600, .tBERS = 10000, .sdr_timing_modes = 0x1f };
static struct nand_interface_config iface_cfg;
static u8 oob_poi_buf[4096 + 224];

/* nand_scan() in outline, from the v7.3 sequence: nand_reset_interface()
 * (nand_base.c:798), attach_chip (:6509), nand_choose_best_sdr_timings()
 * (:973), nand_setup_interface() (:839-910). */
int nand_scan(struct nand_chip *chip, unsigned int max_chips)
{
	const struct nand_controller_ops *ops = chip->controller->ops;
	struct mtd_info *mtd = nand_to_mtd(chip);
	struct nand_interface_config reset_cfg = { .type = NAND_SDR_IFACE };
	u8 param[ONFI_SUBFEATURE_PARAM_LEN] = { 0 };
	int mode, ret;

	mtd->writesize = 4096;
	mtd->oobsize = 224;
	mtd->erasesize = 256 * 1024;
	mtd->size = 1ULL << 30;
	chip->page_shift = 12;
	chip->chip_shift = 30;
	chip->oob_poi = oob_poi_buf;
	chip->parameters.onfi = &fake_onfi;
	chip->parameters.supports_set_get_features = true;

	if (ops->setup_interface) {
		ret = ops->setup_interface(chip, 0, &reset_cfg);
		if (ret)
			return ret;
	}
	ret = fake_reset_op(chip);
	if (ret)
		return ret;

	ret = ops->attach_chip(chip);
	if (ret)
		return ret;
	if (!ops->setup_interface)
		return 0;

	for (mode = fls_(fake_onfi.sdr_timing_modes) - 1; mode >= 0; mode--) {
		iface_cfg.type = NAND_SDR_IFACE;
		iface_cfg.timings.mode = mode;
		if (!ops->setup_interface(chip, NAND_DATA_IFACE_CHECK_ONLY, &iface_cfg)) {
			chip->best_interface_config = &iface_cfg;
			break;
		}
	}
	if (mode < 0)
		return -EOPNOTSUPP;

	param[0] = iface_cfg.timings.mode | ONFI_DATA_INTERFACE_SDR;
	{
		u8 feat = ONFI_FEATURE_ADDR_TIMING_MODE;
		struct nand_op_instr set[] = {
			NAND_OP_CMD(NAND_CMD_SET_FEATURES, 0),
			NAND_OP_ADDR(1, &feat, 0),
			NAND_OP_8BIT_DATA_OUT(ONFI_SUBFEATURE_PARAM_LEN, param, 0),
			NAND_OP_WAIT_RDY(TIMEOUT_TRST_MS, 0),
		};
		struct nand_op_instr get[] = {
			NAND_OP_CMD(NAND_CMD_GET_FEATURES, 0),
			NAND_OP_ADDR(1, &feat, 0),
			NAND_OP_WAIT_RDY(TIMEOUT_TRST_MS, 0),
			NAND_OP_8BIT_DATA_IN(ONFI_SUBFEATURE_PARAM_LEN, param, 0),
		};

		ret = fake_exec(chip, set, 4);
		if (ret)
			return ret;

		ret = ops->setup_interface(chip, 0, chip->best_interface_config);
		if (ret)
			return ret;

		memset(param, 0, sizeof(param));
		ret = fake_exec(chip, get, 4);
		if (ret)
			return ret;
	}
	if (param[0] != (iface_cfg.timings.mode | ONFI_DATA_INTERFACE_SDR)) {
		k_log("WARN", "timing mode %u not acknowledged by the chip",
		      iface_cfg.timings.mode);
		return -EIO;
	}
	return 0;
}

/* ----------------------------------------------------------- tests ---- */
static int fails;

#define CHECK(c, what)                                                     \
	do {                                                               \
		if (c) {                                                   \
			printf("PASS %s\n", what);                         \
		} else {                                                   \
			printf("FAIL %s\n", what);                         \
			fails++;                                           \
		}                                                          \
	} while (0)

static struct platform_device pdev;
static struct al_nand_data *nand;
static struct nand_chip *chip;

/* Run the REAL al_nand_probe() against the model. */
static int do_probe(void)
{
	struct al_nand_dev_properties dp = { 0 };
	struct al_nand_ecc_config ec = { 0 };
	struct al_nand_extra_dev_properties xp = { 0 };
	int ret;

	memset(&ctl, 0, sizeof(ctl));
	k_now_us = 1000000;
	k_err_count = k_warn_count = 0;
	ctl.page_data_byte = 0xff;
	ctl.oob_byte = 0xff;

	/* what the bootloader left in the PBS: 4 KiB page, BCH-8 / 512 B, ECC on */
	xp.pageSize = 4096;
	xp.blockSize = 4096 * 64;
	xp.eccIsEnabled = 1;
	xp.wordSize = 1;
	dp.pageSize = AL_NAND_DEVICE_PAGE_SIZE_4K;
	dp.num_col_cyc = 2;
	dp.num_row_cyc = 3;
	ec.algorithm = AL_NAND_ECC_ALGORITHM_BCH;
	ec.num_corr_bits = AL_NAND_ECC_BCH_NUM_CORR_BITS_8;
	ec.messageSize = 0;
	ec.spareAreaOffset = 4096 + 4; /* box dmesg: "spare off 4100" */
	al_nand_properties_encode(ctl.pbs, &dp, &ec, &xp);

	memset(&pdev, 0, sizeof(pdev));
	quiet = 1; /* probe's dev_info chatter */
	ret = al_nand_probe(&pdev);
	quiet = 0;
	k_clk_err = 0;
	fake_clk.rate = 500000000;
	return ret;
}

static void bind(void)
{
	nand = platform_get_drvdata(&pdev);
	chip = &nand->chip;
}

static int t_probe_sanity(void)
{
	int ret = do_probe();

	CHECK(ret == 0, "real probe() succeeds against the model");
	if (ret)
		return 1;
	bind();
	CHECK(chip->controller->ops->exec_op == al_nand_exec_op, "exec_op is installed");
	CHECK(nand->rdy_poll_ms == 13, "ready bound derived from ONFI: 13 ms");
	return 0;
}

/* #276 / #302: an erase must complete, quietly, with the device ready. */
static void erase_case(enum stall stall, const char *name)
{
	unsigned long long t0;
	char m[128];
	int ret;

	if (do_probe()) {
		CHECK(0, "probe");
		return;
	}
	bind();
	ctl.stall = stall;
	ctl.ncmd = 0;
	k_err_count = 0;
	t0 = k_now_us;
	ret = nand_erase_op(chip, 0);

	snprintf(m, sizeof(m), "%s: erase returns 0 (got %d)", name, ret);
	CHECK(ret == 0, m);
	snprintf(m, sizeof(m), "%s: no timeout logged (%d errors)", name, k_err_count);
	CHECK(k_err_count == 0, m);
	snprintf(m, sizeof(m), "%s: device ready when erase returns (tBERS not abandoned)", name);
	CHECK(k_now_us >= ctl.busy_until_us, m);
	snprintf(m, sizeof(m), "%s: took %llu us, bounded by the ready bound", name, k_now_us - t0);
	CHECK(k_now_us - t0 < 20000, m);
}

static int t_erase_stall_status(void) { erase_case(STALL_STATUS_CMD, "status stalls"); return 0; }
static int t_erase_stall_erase2(void) { erase_case(STALL_ERASE2_CMD, "erase2 stalls"); return 0; }
static int t_erase_no_stall(void) { erase_case(STALL_NONE, "no stall"); return 0; }

/* The 64 us bound must still catch a stuck CMD/ADDRESS FIFO on an idle device. */
static int t_stuck_addr_keeps_short_bound(void)
{
	unsigned long long t0;
	u8 id[4];
	int ret;

	if (do_probe())
		return 1;
	bind();
	quiet = 1;
	ctl.stuck_addr = 1;
	k_err_count = 0;
	t0 = k_now_us;
	ret = fake_readid_op(chip, 0, id, sizeof(id));
	quiet = 0;

	CHECK(ret == -ETIMEDOUT, "stuck ADDRESS entry returns -ETIMEDOUT");
	CHECK(k_now_us - t0 < 200, "...within ~64 us, not the 13 ms ready bound");
	return 0;
}

/* #292: an uncorrectable page whose raw re-read FAILS is an error, not blank. */
static void reread_case(int fail_reread, int page_byte, int expect_ret_neg,
			unsigned int expect_failed, const char *name)
{
	u8 buf[4096];
	char m[160];
	int ret;

	if (do_probe()) {
		CHECK(0, "probe");
		return;
	}
	bind();
	ctl.page_data_byte = page_byte;
	ctl.latch_uncorr_on_read = 1; /* the ECC read comes back uncorrectable */
	ctl.fail_reads_from = fail_reread ? 2 : 0; /* ...the re-reads are 2 and 3 */
	quiet = 1;
	ret = al_nand_ecc_read_page(chip, buf, 0, 7);
	quiet = 0;

	snprintf(m, sizeof(m), "%s: ret %d, %s", name, ret, expect_ret_neg ? "negative" : "0");
	CHECK(expect_ret_neg ? ret < 0 : ret == 0, m);
	snprintf(m, sizeof(m), "%s: ecc_stats.failed == %u (got %u)", name, expect_failed,
		 chip->mtd.ecc_stats.failed);
	CHECK(chip->mtd.ecc_stats.failed == expect_failed, m);
}

static int t_reread_failure(void)
{
	reread_case(1, 0xff, 1, 0, "re-read times out");
	return 0;
}

static int t_reread_blank_page(void)
{
	reread_case(0, 0xff, 0, 0, "blank page, re-read ok");
	return 0;
}

static int t_reread_parityless_page(void)
{
	/* #274: data programmed, parity never written -> genuinely uncorrectable */
	reread_case(0, 0xa5, 0, 1, "data without parity");
	return 0;
}

/* #292 box hook: inject_irq_timeout scoped to the erased-page re-read. */
static int t_inject_reread_fails_read(void)
{
	u8 buf[4096];

	if (do_probe())
		return 1;
	bind();
	atomic_set(&nand->inject_irq_timeout, 1);
	ctl.latch_uncorr_on_read = 1; /* blank page: ECC says uncorrectable */
	quiet = 1;
	CHECK(al_nand_ecc_read_page(chip, buf, 0, 7) == -ETIMEDOUT,
	      "armed: uncorrectable read whose re-read is injected returns -ETIMEDOUT");
	quiet = 0;
	CHECK(chip->mtd.ecc_stats.failed == 0, "...not counted as an ECC failure");
	CHECK(nand->inject_fired == 1 && atomic_read(&nand->inject_irq_timeout) == 0,
	      "...one injection consumed and counted");
	CHECK(!nand->in_reread, "...scope flag clear");

	ctl.page_data_byte = 0x5a;
	CHECK(al_nand_ecc_read_page(chip, buf, 0, 8) == 0 && buf[0] == 0x5a &&
		      buf[4095] == 0x5a,
	      "next page reads its own data: no stale error, no FIFO leftovers");
	CHECK(nand->inject_fired == 1, "...and nothing more injected");
	return 0;
}

static int t_inject_scope(void)
{
	u8 buf[4096];
	u8 b;
	int ret;

	if (do_probe())
		return 1;
	bind();
	atomic_set(&nand->inject_irq_timeout, 1);
	ctl.page_data_byte = 0x5a;
	CHECK(al_nand_ecc_read_page(chip, buf, 0, 7) == 0 && buf[0] == 0x5a,
	      "reread scope: a clean ECC read is not injected");
	b = 0;
	CHECK(nand_status_op(chip, &b) == 0 && b != AL_NAND_READ_POISON,
	      "reread scope: a status read is not injected");
	CHECK(atomic_read(&nand->inject_irq_timeout) == 1 && nand->inject_fired == 0,
	      "...count untouched");

	CHECK(al_nand_inject_on_set(nand, "any\n") == 0 && nand->inject_any,
	      "inject_on=any accepted");
	quiet = 1;
	b = 0;
	ret = nand_status_op(chip, &b);
	quiet = 0;
	CHECK(b == AL_NAND_READ_POISON && ret == -ETIMEDOUT,
	      "any scope: the status read is poisoned and returns -ETIMEDOUT");
	CHECK(al_nand_inject_on_set(nand, "bogus") == -EINVAL && nand->inject_any,
	      "an unknown scope is refused and changes nothing");
	return 0;
}

static int t_inject_debugfs_knobs(void)
{
	struct dfs_entry *e;
	struct file f = { 0 };
	char out[16] = { 0 };
	loff_t pos = 0;

	if (do_probe())
		return 1;
	bind();
	e = dfs_find("inject_irq_timeout");
	CHECK(e && e->data == &nand->inject_irq_timeout, "inject_irq_timeout registered");
	e = dfs_find("inject_fired");
	CHECK(e && e->data == &nand->inject_fired, "inject_fired registered");
	e = dfs_find("inject_on");
	CHECK(e && e->fops && e->fops->write && e->fops->read, "inject_on registered");
	if (!e || !e->fops)
		return 1;
	f.private_data = e->data;
	CHECK(e->fops->read(&f, out, sizeof(out), &pos) == 7 && !strcmp(out, "reread\n"),
	      "inject_on defaults to reread");
	CHECK(e->fops->write(&f, "any\n", 4, &pos) == 4 && nand->inject_any,
	      "writing 'any' selects any read");
	CHECK(e->fops->write(&f, "nope", 4, &pos) == -EINVAL, "garbage is -EINVAL");
	CHECK(e->fops->write(&f, "reread", 6, &pos) == 6 && !nand->inject_any,
	      "writing 'reread' restores the default");
	return 0;
}

/* #281: the device is told the ONFI mode via feature 0x01, by the core. */
static int t_timing_mode_feature(void)
{
	int ret = do_probe();

	CHECK(ret == 0, "probe succeeds with the core's GET FEATURES verification");
	CHECK(ctl.features[ONFI_FEATURE_ADDR_TIMING_MODE] == 1,
	      "feature 0x01 (ONFI timing mode) holds SDR mode 1");
	CHECK(ctl.features[0xfa] == 0, "nothing written to the vendor address 0xfa");
	return 0;
}

static int t_setup_interface_check_only(void)
{
	struct nand_interface_config c = { .type = NAND_SDR_IFACE };
	const struct nand_controller_ops *ops;
	int n;

	if (do_probe())
		return 1;
	bind();
	ops = chip->controller->ops;
	if (!ops->setup_interface) {
		CHECK(0, "controller provides setup_interface()");
		return 1;
	}
	n = ctl.ncmd;

	c.timings.mode = 1;
	CHECK(ops->setup_interface(chip, NAND_DATA_IFACE_CHECK_ONLY, &c) == 0,
	      "SDR mode 1 accepted");
	c.timings.mode = 2;
	CHECK(ops->setup_interface(chip, NAND_DATA_IFACE_CHECK_ONLY, &c) == -EOPNOTSUPP,
	      "SDR mode 2 refused (above the DT max-onfi-timing-mode cap)");
	c.timings.mode = 0;
	c.type = NAND_NVDDR_IFACE;
	CHECK(ops->setup_interface(chip, NAND_DATA_IFACE_CHECK_ONLY, &c) == -EOPNOTSUPP,
	      "NV-DDR refused");
	CHECK(ctl.ncmd == n, "CHECK_ONLY touched no hardware");
	return 0;
}

/* #275: the cap comes from the module parameter, else the DT, else the chip. */
static void timing_case(int param, int dt, unsigned int want_mode, unsigned int want_cap,
			const char *want_src, const char *name)
{
	struct seq_file sf = { 0 };
	struct dfs_entry *e;
	char m[200], line[64];
	int ret;

	max_timing_mode = param;
	k_dt_max_mode = dt;
	ret = do_probe();
	max_timing_mode = -1;
	k_dt_max_mode = 1;
	snprintf(m, sizeof(m), "%s: probe succeeds (%d)", name, ret);
	CHECK(ret == 0, m);
	if (ret)
		return;
	bind();
	snprintf(m, sizeof(m), "%s: cap %u from %s (got %u from %s)", name, want_cap, want_src,
		 nand->max_mode, nand->max_mode_src);
	CHECK(nand->max_mode == want_cap && !strcmp(nand->max_mode_src, want_src), m);
	snprintf(m, sizeof(m), "%s: controller and chip feature 0x01 at mode %u (got %u, %u)",
		 name, want_mode, nand->timing_mode, ctl.features[ONFI_FEATURE_ADDR_TIMING_MODE]);
	CHECK(nand->timing_mode == want_mode &&
		      ctl.features[ONFI_FEATURE_ADDR_TIMING_MODE] == want_mode, m);
	snprintf(m, sizeof(m), "%s: tWC %u ps from the ONFI table (got %u)", name,
		 al_nand_onfi_twc_ns[want_mode] * 1000, nand->twc_ps);
	CHECK(nand->twc_ps == al_nand_onfi_twc_ns[want_mode] * 1000u, m);

	e = dfs_find("timing");
	CHECK(e && e->data == nand, "debugfs timing registered");
	sf.private = nand;
	al_nand_timing_show(&sf, NULL);
	snprintf(line, sizeof(line), "mode %u\ntWC_ps %u\n", want_mode, nand->twc_ps);
	snprintf(m, sizeof(m), "%s: debugfs timing reads '%.*s'", name, (int)strcspn(sf.buf, "\n"),
		 sf.buf);
	CHECK(!strncmp(sf.buf, line, strlen(line)) && strstr(sf.buf, "chip_modes 0x1f"), m);
}

static int t_timing_mode_cap(void)
{
	timing_case(-1, 1, 1, 1, "dt", "DT <1>");
	timing_case(-1, -1, 4, 5, "none", "no DT property: chip's best");
	timing_case(3, 1, 3, 3, "max_timing_mode", "param 3 overrides DT <1>");
	timing_case(9, 1, 4, 5, "max_timing_mode", "param 9 clamped to 5");
	timing_case(-1, 7, 4, 5, "dt", "DT <7> clamped to 5");
	timing_case(0, 1, 0, 0, "max_timing_mode", "param 0");
	return 0;
}

static int t_setup_interface_programs_controller(void)
{
	struct nand_interface_config c = { .type = NAND_SDR_IFACE };
	const struct nand_controller_ops *ops;
	unsigned int slow, fast;

	if (do_probe())
		return 1;
	bind();
	ops = chip->controller->ops;
	if (!ops->setup_interface) {
		CHECK(0, "controller provides setup_interface()");
		return 1;
	}

	c.timings.mode = 0;
	CHECK(ops->setup_interface(chip, 0, &c) == 0, "mode 0 programmed");
	slow = nand->dev_props.timing.tWRP;
	c.timings.mode = 1;
	CHECK(ops->setup_interface(chip, 0, &c) == 0, "mode 1 programmed");
	fast = nand->dev_props.timing.tWRP;

	CHECK(slow == 27 && fast == 13,
	      "tWRP follows the mode table at the 500 MHz DT clock (54 ns -> 27, 27 ns -> 13 cycles)");
	CHECK(nand->dev_props.timingMode == AL_NAND_DEVICE_TIMING_MODE_MANUAL,
	      "controller stays in MANUAL timing (RMN 2903)");
	return 0;
}

static int t_write_byte_is_a_data_cycle(void)
{
	u8 b = 0x5a;

	if (do_probe())
		return 1;
	bind();
	CHECK(nand_write_data_op(chip, &b, 1, true) == 0, "force_8bit data-out succeeds");
	CHECK(ctl.cmd_log[ctl.ncmd - 1] ==
		      AL_NAND_CMD_SEQ_ENTRY(AL_NAND_COMMAND_TYPE_STATUS_WRITE, 0x5a),
	      "force_8bit data-out emits one STATUS_WRITE entry carrying the byte");
	return 0;
}

/* #303: the ISR and the waiter both read-modify-write nfc_int_en. */
static int t_int_en_rmw_is_locked(void)
{
	u8 b;
	int ret;

	if (do_probe())
		return 1;
	bind();
	ctl.read_delay_us = 30; /* the ISR path: the bit rises after the wait starts */
	ctl.int_en_writes = ctl.int_en_unlocked = 0;
	ret = nand_status_op(chip, &b);

	CHECK(ctl.int_en_writes >= 2, "the wait enabled and disabled nfc_int_en");
	CHECK(ctl.int_en_unlocked == 0, "every nfc_int_en update ran under a lock");
	CHECK(ctl.isr_calls >= 1, "the interrupt was taken");
	CHECK(ret == 0, "the interrupt-driven read succeeded");
	return 0;
}

static int t_wait_leaves_nothing_armed(void)
{
	uint32_t en;
	u8 b;

	if (do_probe())
		return 1;
	bind();
	(void)nand_status_op(chip, &b); /* data already there: no interrupt needed */
	en = *(uint32_t *)(ctl.regs + REG(nfc_int_en));

	CHECK(en == 0, "no interrupt bit stays enabled after a successful wait");
	return 0;
}

/* #293.1: no clock is an error, not a guessed 375 MHz; a 0 Hz clock too. */
static int t_probe_fails_without_clock(void)
{
	int ret;

	k_clk_err = -EPROBE_DEFER;
	ret = do_probe();
	CHECK(ret == -EPROBE_DEFER, "missing clock propagates the error (defer)");
	return 0;
}

static int t_probe_rejects_zero_clock(void)
{
	int ret;

	fake_clk.rate = 0;
	ret = do_probe();
	CHECK(ret < 0, "a clock reporting 0 Hz fails probe");
	return 0;
}

static int t_probe_uses_the_dt_clock(void)
{
	if (do_probe())
		return 1;
	bind();
	CHECK(nand->dev_props.timing.tWRP == 13,
	      "timings derive from the clock's real rate (mode 1 tWRP: 13 cycles at 500 MHz)");
	return 0;
}

/* #293.2: a shared line that is not ours must say so. */
static int t_isr_spurious_returns_none(void)
{
	int ret, done;

	if (do_probe())
		return 1;
	bind();
	ctl.last_cmd = NAND_CMD_STATUS;
	rd_fill(4); /* a request is outstanding: BUF_RDRDY is asserted */
	CHECK(stat_now() & AL_NAND_INTR_STATUS_BUF_RDRDY, "status shows BUF_RDRDY");

	done = nand->complete.done;
	ret = al_nand_isr(k_irq_ret, nand);
	CHECK(ret == IRQ_NONE, "asserted status but nothing armed -> IRQ_NONE");
	CHECK(nand->complete.done == done, "...and no wakeup is generated");

	al_nand_irq_arm(nand, AL_NAND_INTR_STATUS_BUF_RDRDY);
	ret = al_nand_isr(k_irq_ret, nand);
	CHECK(ret == IRQ_HANDLED, "an armed bit asserted -> IRQ_HANDLED");
	CHECK(nand->complete.done == done + 1, "...with a wakeup");
	CHECK(nand->irq_armed == 0, "...and the bit disarmed");
	return 0;
}

/* #293.3: a caller that supplies OOB is served or refused, never WARNed. */
static int t_read_page_oob_required(void)
{
	u8 buf[4096];
	int ret;

	if (do_probe())
		return 1;
	bind();
	ctl.oob_byte = 0x5c;
	k_warn_count = 0;
	ret = al_nand_ecc_read_page(chip, buf, 1, 7);

	CHECK(ret >= 0, "read_page(oob_required) succeeds");
	CHECK(k_warn_count == 0, "...without a WARN");
	CHECK(chip->oob_poi[2] == 0x5c && chip->oob_poi[223] == 0x5c,
	      "...and chip->oob_poi holds the raw OOB");
	return 0;
}

static int t_write_page_oob_required(void)
{
	u8 buf[4096] = { 0 };
	int n, ret;

	if (do_probe())
		return 1;
	bind();
	k_warn_count = 0;
	n = ctl.ncmd;
	ret = al_nand_ecc_write_page(chip, buf, 1, 7);

	CHECK(ret == -ENOTSUPP, "write_page(oob_required) is refused with -ENOTSUPP");
	CHECK(k_warn_count == 0, "...without a WARN (not userspace-triggerable)");
	CHECK(ctl.ncmd == n, "...before anything reaches the device");
	return 0;
}

/* #275: parity count is the HAL's (8 x 16 for BCH-8 / 512 B), not oobsize - 4. */
static int t_ecc_bytes_from_hal(void)
{
	struct mtd_oob_region r;
	struct mtd_info *mtd;
	u8 buf[4096] = { 0 };
	int ret, avail = 0, i;

	if (do_probe())
		return 1;
	bind();
	mtd = nand_to_mtd(chip);

	CHECK(nand->ecc_offset == 4, "ecc_offset 4 (PBS spare offset - page)");
	CHECK(nand->ecc_bytes == 128, "ecc_bytes 128 = 8 codewords x 16 B");
	CHECK(chip->ecc.bytes == 16 && chip->ecc.total == 128,
	      "ecc.bytes 16 per step, total 128");
	CHECK(mtd->ooblayout->ecc(mtd, 0, &r) == 0 && r.offset == 4 && r.length == 128,
	      "ooblayout ecc = [4, 132)");
	CHECK(mtd->ooblayout->ecc(mtd, 1, &r) == -ERANGE, "...one ecc section");
	CHECK(mtd->ooblayout->free(mtd, 0, &r) == 0 && r.offset == 2 && r.length == 2,
	      "free section 0 = [2, 4)");
	CHECK(mtd->ooblayout->free(mtd, 1, &r) == 0 && r.offset == 132 && r.length == 92,
	      "free section 1 = [132, 224)");
	for (i = 0; mtd->ooblayout->free(mtd, i, &r) == 0; i++)
		avail += r.length;
	CHECK(avail == 94, "oobavail 94");

	ret = al_nand_ecc_write_page(chip, buf, 0, 7);
	CHECK(ret == 0, "ecc write_page succeeds");
	CHECK(ctl.spare_write_count == 128, "SPARE_WRITE_COUNT carries 128, not 220");
	return 0;
}

/* #320: the FIFO drain behind data-out is bounded by the data still to clock out. */
static void data_out_case(unsigned int mode, unsigned int ns_per_byte, int expect_ok,
			  const char *name)
{
	struct nand_interface_config c = { .type = NAND_SDR_IFACE };
	u8 buf[4096] = { 0 };
	char m[160];
	int ret;

	if (do_probe()) {
		CHECK(0, "probe");
		return;
	}
	bind();
	c.timings.mode = mode;
	chip->controller->ops->setup_interface(chip, 0, &c);
	ctl.wr_ns_per_byte = ns_per_byte;
	k_err_count = 0;
	quiet = !expect_ok;
	ret = al_nand_ecc_write_page(chip, buf, 0, 7);
	quiet = 0;

	snprintf(m, sizeof(m), "%s: write_page %s (got %d)", name,
		 expect_ok ? "succeeds" : "times out", ret);
	CHECK(expect_ok ? ret == 0 : ret == -ETIMEDOUT, m);
	snprintf(m, sizeof(m), "%s: %d errors logged", name, k_err_count);
	CHECK(expect_ok ? k_err_count == 0 : k_err_count >= 1, m);
}

static int t_data_out_bound(void)
{
	if (do_probe())
		return 1;
	bind();
	nand->data_out_pending = true;
	CHECK(al_nand_cmd_fifo_limit_us(nand) == 64 + 36,
	      "mode 1 bound: 64 + 1.25 x (512 + 128) x 45 ns = 100 us");
	nand->twc_ps = al_nand_onfi_twc_ns[4] * 1000;
	CHECK(al_nand_cmd_fifo_limit_us(nand) == 64 + 20,
	      "mode 4 bound: 64 + 1.25 x (512 + 128) x 25 ns = 84 us");
	nand->data_out_pending = false;
	CHECK(al_nand_cmd_fifo_limit_us(nand) == 64, "no data out: 64 us");

	/* mode 0 at tWC leaves ~100 us to clock out: over the old flat 64 us */
	data_out_case(0, 100, 1, "mode 0, device at tWC");
	data_out_case(1, 45, 1, "mode 1, device at tWC");
	data_out_case(4, 25, 1, "mode 4, device at tWC");
	/* 3x slower than tWC is a fault: still caught, at the derived bound */
	data_out_case(1, 135, 0, "mode 1, device at 3 x tWC");
	return 0;
}

/* #268: exec_op refuses what nothing here drives, without touching hardware. */
static int t_exec_op_check_only(void)
{
	const struct nand_controller_ops *ops;
	u8 buf[8], a = 0;
	int n;

	if (do_probe())
		return 1;
	bind();
	ops = chip->controller->ops;
	n = ctl.ncmd;
	{
		struct nand_op_instr cache[] = { NAND_OP_CMD(NAND_CMD_READCACHESEQ, 0) };
		struct nand_op_instr bare[] = { NAND_OP_DATA_IN(4, buf, 0) };
		struct nand_op_instr odd[] = { NAND_OP_DATA_OUT(3, buf, 0) };
		struct nand_op_instr odd8[] = { NAND_OP_8BIT_DATA_OUT(3, buf, 0) };
		struct nand_op_instr ok[] = {
			NAND_OP_CMD(NAND_CMD_READID, 0), NAND_OP_ADDR(1, &a, 0),
			NAND_OP_8BIT_DATA_IN(4, buf, 0),
		};
		struct nand_operation o;

		o = (struct nand_operation){ .instrs = cache, .ninstrs = 1 };
		CHECK(ops->exec_op(chip, &o, true) == -ENOTSUPP, "sequential cache read refused");
		o = (struct nand_operation){ .instrs = bare, .ninstrs = 1 };
		CHECK(ops->exec_op(chip, &o, true) == -ENOTSUPP, "bare data read (probe) refused");
		o = (struct nand_operation){ .instrs = odd, .ninstrs = 1 };
		CHECK(ops->exec_op(chip, &o, true) == -ENOTSUPP, "unaligned 16-bit data-out refused");
		o = (struct nand_operation){ .instrs = odd8, .ninstrs = 1 };
		CHECK(ops->exec_op(chip, &o, true) == 0, "force_8bit data-out of any length accepted");
		o = (struct nand_operation){ .instrs = ok, .ninstrs = 3 };
		CHECK(ops->exec_op(chip, &o, true) == 0, "READID shape accepted");
	}
	CHECK(ctl.ncmd == n, "check_only reached no hardware");
	return 0;
}

/* #268: a DATA_IN that is not a whole number of words returns exactly len bytes. */
static int t_data_in_short_tail(void)
{
	u8 buf[8];

	if (do_probe())
		return 1;
	bind();
	ctl.page_data_byte = 0x5a;
	memset(buf, 0, sizeof(buf));
	CHECK(nand_read_page_op(chip, 3, 0, buf, 6) == 0, "6-byte page read succeeds");
	CHECK(buf[0] == 0x5a && buf[5] == 0x5a && buf[6] == 0 && buf[7] == 0,
	      "...exactly 6 bytes written");
	return 0;
}

/* #268: WAITRDY is bounded by the core's timeout_ms and names the expiry. */
static int t_waitrdy_timeout(void)
{
	struct nand_op_instr w[] = { NAND_OP_WAIT_RDY(2, 0) };
	unsigned long long t0;
	int ret;

	if (do_probe())
		return 1;
	bind();
	ctl.busy_until_us = k_now_us + 1000000;
	t0 = k_now_us;
	k_err_count = 0;
	quiet = 1;
	ret = fake_exec(chip, w, 1);
	quiet = 0;
	CHECK(ret == -ETIMEDOUT, "a device that stays busy returns -ETIMEDOUT");
	CHECK(k_err_count == 1, "...and logs it once");
	CHECK(k_now_us - t0 < 5000, "...at the 2 ms limit, not the 1 s busy time");
	return 0;
}

static const struct {
	const char *name;
	int (*fn)(void);
} tests[] = {
	{ "probe_sanity", t_probe_sanity },
	{ "erase_stall_status", t_erase_stall_status },
	{ "erase_stall_erase2", t_erase_stall_erase2 },
	{ "erase_no_stall", t_erase_no_stall },
	{ "stuck_addr_keeps_short_bound", t_stuck_addr_keeps_short_bound },
	{ "reread_failure", t_reread_failure },
	{ "reread_blank_page", t_reread_blank_page },
	{ "reread_parityless_page", t_reread_parityless_page },
	{ "inject_reread_fails_read", t_inject_reread_fails_read },
	{ "inject_scope", t_inject_scope },
	{ "inject_debugfs_knobs", t_inject_debugfs_knobs },
	{ "timing_mode_feature", t_timing_mode_feature },
	{ "timing_mode_cap", t_timing_mode_cap },
	{ "setup_interface_check_only", t_setup_interface_check_only },
	{ "setup_interface_programs_controller", t_setup_interface_programs_controller },
	{ "write_byte_is_a_data_cycle", t_write_byte_is_a_data_cycle },
	{ "int_en_rmw_is_locked", t_int_en_rmw_is_locked },
	{ "wait_leaves_nothing_armed", t_wait_leaves_nothing_armed },
	{ "probe_fails_without_clock", t_probe_fails_without_clock },
	{ "probe_rejects_zero_clock", t_probe_rejects_zero_clock },
	{ "probe_uses_the_dt_clock", t_probe_uses_the_dt_clock },
	{ "isr_spurious_returns_none", t_isr_spurious_returns_none },
	{ "read_page_oob_required", t_read_page_oob_required },
	{ "write_page_oob_required", t_write_page_oob_required },
	{ "ecc_bytes_from_hal", t_ecc_bytes_from_hal },
	{ "data_out_bound", t_data_out_bound },
	{ "exec_op_check_only", t_exec_op_check_only },
	{ "data_in_short_tail", t_data_in_short_tail },
	{ "waitrdy_timeout", t_waitrdy_timeout },
};

int main(int argc, char **argv)
{
	for (size_t i = 0; i < ARRAY_SIZE(tests); i++) {
		if (argc > 1 && strcmp(argv[1], tests[i].name))
			continue;
		tests[i].fn();
		if (argc > 1)
			return fails ? 1 : 0;
	}
	return argc > 1 ? 2 : (fails ? 1 : 0);
}
