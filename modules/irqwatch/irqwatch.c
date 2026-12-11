// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * irqwatch - catch a corrupted saved LR in the IRQ entry path (#414).
 *
 * Probes irq_enter_rcu (default; funcs=): entry saves the true x30; before the `ldp x29,x30,[sp],#N`
 * epilogue the stack slot is compared with it; at the following `ret` x30 is compared again.
 * Memory bad -> a store/DMA/other CPU hit the slot. Memory good, x30 bad -> the CPU datapath.
 * A bad value is repaired so the box keeps running and every hit is counted.
 * A per-CPU hardware watchpoint on the idle-context slot logs the writer pc inside the window.
 * Stats: /sys/kernel/debug/irqwatch.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */
#include <linux/debugfs.h>
#include <linux/hw_breakpoint.h>
#include <linux/kprobes.h>
#include <linux/kallsyms.h>
#include <linux/module.h>
#include <linux/perf_event.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <asm/sysreg.h>

#define MAXPROBE 16
#define RING 24
#define DEPTH 8

static char *funcs = "irq_enter_rcu";
module_param(funcs, charp, 0444);
MODULE_PARM_DESC(funcs, "comma list of functions to guard (frame record via stp/ldp x29,x30)");
static bool watch = true;
module_param(watch, bool, 0444);
MODULE_PARM_DESC(watch, "arm the per-CPU hardware watchpoint on the idle-context LR slot");
static bool repair = true;
module_param(repair, bool, 0644);
MODULE_PARM_DESC(repair, "write the true LR back (memory) / into x30 (register) so the box continues");

struct ring_ent {
	u64 pc, old, sp, lr;
};

struct cpu_state {
	u64 lr[DEPTH];		/* true x30 at function entry, per nesting level */
	int depth;
	u64 slot;		/* LR slot VA last seen in an idle context */
	u64 slot_seen;
	bool in_win;
	struct ring_ent ring[RING];
	int nring;
	u64 enters, checks, mem_bad, reg_bad, wp_hits, wp_in_win;
	struct perf_event *wp;
};
static DEFINE_PER_CPU(struct cpu_state, cs);

struct guard {
	char name[48];
	struct kprobe entry, ldp[MAXPROBE], ret[MAXPROBE];
	int nldp;
};
static struct guard guards[4];
static int nguards;
static struct dentry *dbg;
static struct delayed_work arm_work;
static bool stopping;

static void dump_ring(struct cpu_state *s)
{
	int i;

	for (i = 0; i < s->nring && i < RING; i++)
		pr_emerg("irqwatch:   wr[%d] pc=%pS old=%016llx sp=%016llx lr=%pS\n", i, (void *)s->ring[i].pc,
			 s->ring[i].old, s->ring[i].sp, (void *)s->ring[i].lr);
	if (s->nring > RING)
		pr_emerg("irqwatch:   (%d more writes not shown)\n", s->nring - RING);
}

static int entry_pre(struct kprobe *p, struct pt_regs *r)
{
	struct cpu_state *s = this_cpu_ptr(&cs);

	if (s->depth < DEPTH)
		s->lr[s->depth] = r->regs[30];
	s->depth++;
	s->enters++;
	s->in_win = true;
	s->nring = 0;
	return 0;
}

static int ldp_pre(struct kprobe *p, struct pt_regs *r)
{
	struct cpu_state *s = this_cpu_ptr(&cs);
	u64 *slot = (u64 *)(r->sp + 8);	/* ldp x29,x30,[sp],#N: x30 at sp+8 */
	u64 v, want;

	if (s->depth < 1 || s->depth > DEPTH)
		return 0;
	want = s->lr[s->depth - 1];
	v = READ_ONCE_NOCHECK(*slot);
	s->checks++;
	if (is_idle_task(current)) {
		if ((u64)slot == s->slot)
			s->slot_seen++;
		else {
			s->slot = (u64)slot;
			s->slot_seen = 1;
		}
	}
	if (v != want) {
		s->mem_bad++;
		pr_emerg("irqwatch: cpu%d MEMORY BAD %pS: slot %016llx = %016llx, want %016llx (%pS) sp=%016llx idle=%d\n",
			 smp_processor_id(), (void *)r->pc, (u64)slot, v, want, (void *)want, r->sp, is_idle_task(current));
		dump_ring(s);
		dump_stack();
		if (repair)
			*(volatile u64 *)slot = want;
	}
	return 0;
}

static int ret_pre(struct kprobe *p, struct pt_regs *r)
{
	struct cpu_state *s = this_cpu_ptr(&cs);
	u64 want;

	if (s->depth < 1 || s->depth > DEPTH)
		return 0;
	want = s->lr[--s->depth];
	s->in_win = false;
	if (r->regs[30] != want) {
		s->reg_bad++;
		pr_emerg("irqwatch: cpu%d REGISTER BAD at ret %pS: x30=%016llx want %016llx (%pS) x29=%016llx sp=%016llx\n",
			 smp_processor_id(), (void *)r->pc, r->regs[30], want, (void *)want, r->regs[29], r->sp);
		dump_ring(s);
		if (repair)
			r->regs[30] = want;
	}
	return 0;
}

static void wp_handler(struct perf_event *bp, struct perf_sample_data *data, struct pt_regs *r)
{
	struct cpu_state *s = this_cpu_ptr(&cs);

	s->wp_hits++;
	if (!s->in_win)
		return;
	s->wp_in_win++;
	if (s->nring < RING) {
		struct ring_ent *e = &s->ring[s->nring];

		e->pc = r->pc;
		e->old = READ_ONCE_NOCHECK(*(u64 *)s->slot);
		e->sp = r->sp;
		e->lr = r->regs[30];
	}
	s->nring++;
}

static void arm_fn(struct work_struct *w)
{
	int cpu, pending = 0;

	if (stopping)
		return;
	for_each_online_cpu(cpu) {
		struct cpu_state *s = per_cpu_ptr(&cs, cpu);
		struct perf_event_attr attr;
		struct perf_event *ev;

		if (s->wp)
			continue;
		if (s->slot_seen < 50) {
			pending++;
			continue;
		}
		hw_breakpoint_init(&attr);
		attr.bp_addr = s->slot;
		attr.bp_len = HW_BREAKPOINT_LEN_8;
		attr.bp_type = HW_BREAKPOINT_W;
		ev = perf_event_create_kernel_counter(&attr, cpu, NULL, wp_handler, NULL);
		if (IS_ERR(ev)) {
			pr_err("irqwatch: cpu%d watchpoint at %016llx failed: %ld\n", cpu, s->slot, PTR_ERR(ev));
			s->slot_seen = 0;
			s->wp = NULL;
			continue;
		}
		s->wp = ev;
		pr_info("irqwatch: cpu%d watching LR slot %016llx (idle ctx, seen %llu)\n", cpu, s->slot, s->slot_seen);
	}
	if (pending)
		schedule_delayed_work(&arm_work, HZ / 2);
}

static int stats_show(struct seq_file *m, void *v)
{
	int cpu;

	seq_printf(m, "funcs=%s repair=%d\n", funcs, repair);
	for_each_online_cpu(cpu) {
		struct cpu_state *s = per_cpu_ptr(&cs, cpu);

		seq_printf(m, "cpu%d enters=%llu checks=%llu mem_bad=%llu reg_bad=%llu slot=%016llx wp=%s wp_hits=%llu wp_in_win=%llu\n",
			   cpu, s->enters, s->checks, s->mem_bad, s->reg_bad, s->slot, s->wp ? "armed" : "no",
			   s->wp_hits, s->wp_in_win);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(stats);

static unsigned long sym_addr(const char *name)
{
	struct kprobe kp = { .symbol_name = name };
	unsigned long a;

	if (register_kprobe(&kp))
		return 0;
	a = (unsigned long)kp.addr;
	unregister_kprobe(&kp);
	return a;
}

static int add_guard(const char *name)
{
	struct guard *g = &guards[nguards];
	unsigned long a = sym_addr(name), size = 0;
	char buf[KSYM_SYMBOL_LEN], *p;
	u32 *w;
	int i, n;

	if (!a)
		return -ENOENT;
	sprint_symbol(buf, a);
	p = strchr(buf, '/');
	if (p)
		size = simple_strtoul(p + 1, NULL, 16);
	if (!size)
		return -EINVAL;
	strscpy(g->name, name, sizeof(g->name));
	g->entry.addr = (kprobe_opcode_t *)a;
	g->entry.pre_handler = entry_pre;
	w = (u32 *)a;
	n = size / 4;
	for (i = 0; i < n && g->nldp < MAXPROBE; i++) {
		/* ldp x29,x30,[sp],#N (post-index, 64-bit) followed within 3 insns by ret */
		if ((w[i] & 0xffc07fff) == 0xa8c07bfd) {
			int j;

			for (j = 1; j <= 3 && i + j < n; j++)
				if (w[i + j] == 0xd65f03c0)
					break;
			if (i + j >= n || j > 3)
				continue;
			g->ldp[g->nldp].addr = (kprobe_opcode_t *)&w[i];
			g->ldp[g->nldp].pre_handler = ldp_pre;
			g->ret[g->nldp].addr = (kprobe_opcode_t *)&w[i + j];
			g->ret[g->nldp].pre_handler = ret_pre;
			g->nldp++;
		}
	}
	if (!g->nldp) {
		pr_err("irqwatch: %s: no ldp x29,x30 + ret epilogue found\n", name);
		return -ENOENT;
	}
	if (register_kprobe(&g->entry))
		return -EBUSY;
	for (i = 0; i < g->nldp; i++) {
		if (register_kprobe(&g->ldp[i]) || register_kprobe(&g->ret[i]))
			pr_err("irqwatch: %s: epilogue probe %d failed\n", name, i);
	}
	pr_info("irqwatch: guarding %s at %px size %lu, %d epilogue(s)\n", name, (void *)a, size, g->nldp);
	nguards++;
	return 0;
}

static int __init irqwatch_init(void)
{
	char *dup = kstrdup(funcs, GFP_KERNEL), *s = dup, *tok;
	int rc = 0;

	pr_info("irqwatch: L2CTLR_EL1=0x%llx\n", (u64)read_sysreg_s(sys_reg(3, 1, 11, 0, 2)));
	while ((tok = strsep(&s, ",")) && nguards < ARRAY_SIZE(guards)) {
		rc = add_guard(tok);
		if (rc)
			pr_err("irqwatch: %s: %d\n", tok, rc);
	}
	kfree(dup);
	if (!nguards)
		return -ENOENT;
	dbg = debugfs_create_file("irqwatch", 0444, NULL, NULL, &stats_fops);
	INIT_DELAYED_WORK(&arm_work, arm_fn);
	if (watch)
		schedule_delayed_work(&arm_work, HZ);
	return 0;
}

static void __exit irqwatch_exit(void)
{
	int cpu, i, j;

	stopping = true;
	cancel_delayed_work_sync(&arm_work);
	for (i = 0; i < nguards; i++) {
		unregister_kprobe(&guards[i].entry);
		for (j = 0; j < guards[i].nldp; j++) {
			unregister_kprobe(&guards[i].ldp[j]);
			unregister_kprobe(&guards[i].ret[j]);
		}
	}
	for_each_possible_cpu(cpu) {
		struct cpu_state *s = per_cpu_ptr(&cs, cpu);

		if (s->wp)
			perf_event_release_kernel(s->wp);
	}
	debugfs_remove(dbg);
}

module_init(irqwatch_init);
module_exit(irqwatch_exit);
MODULE_DESCRIPTION("saved-LR guard + hardware watchpoint on the IRQ entry path (#414)");
MODULE_LICENSE("GPL");
