// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * A board with the switch in memory: clocks, resets, interrupts, PCS and a PHY,
 * and the register model behind them. The driver is probed on it as on the
 * device.
 */

#include <kunit/clk.h>
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/static_stub.h>
#include <linux/clk-provider.h>
#include <linux/dma-mapping.h>
#include <linux/error-injection.h>
#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/jhash.h>
#include <linux/mdio.h>
#include <linux/mii.h>
#include <linux/moduleparam.h>
#include <linux/of_mdio.h>
#include <linux/of_platform.h>
#include <linux/pcs/pcs-provider.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/smp.h>
#include <linux/stacktrace.h>
#include <net/addrconf.h>
#include <net/pkt_sched.h>

#include "ppe_test_hw.h"

static void ppe_test_soc_desc(const struct ppe_soc **soc, char *desc)
{
	strscpy(desc, (*soc)->name, KUNIT_PARAM_DESC_SIZE);
}

static const struct ppe_soc *ppe_test_socs[] = {
	&ppe_soc_ipq8074,
	&ppe_soc_ipq6018,
};
KUNIT_ARRAY_PARAM(ppe_test_soc, ppe_test_socs, ppe_test_soc_desc);

const void *ppe_test_soc_params(struct kunit *test, const void *prev, char *desc)
{
	return ppe_test_soc_gen_params(test, prev, desc);
}

/* A string that lives as long as the test */
const char *ppe_test_name(struct kunit *test, const char *fmt, ...)
{
	char *s = kunit_kmalloc(test, 80, GFP_KERNEL);
	va_list args;

	KUNIT_ASSERT_NOT_NULL(test, s);
	va_start(args, fmt);
	vsnprintf(s, 80, fmt, args);
	va_end(args);

	return s;
}

/* Faults */

#if IS_BUILTIN(CONFIG_QCOM_PPE_V1) && defined(CONFIG_FUNCTION_ERROR_INJECTION)
/*
 * The driver core needs memory to take a device link down and leaves half of
 * it behind without. The clock framework walks the list of a clock's parents
 * also when there was no memory for it. It is told from the clock by its size. A
 * property of the device tree whose name in sysfs got no memory cannot be replaced.
 * Linux 6.18 warns when there is no memory to map registers. The slab allocator takes a
 * new list of free objects now and then while it is asked for one, and does without.
 */
static bool ppe_test_fail_spares(struct pt_regs *regs)
{
	struct kmem_cache *s = (void *)regs_get_kernel_argument(regs, 0);
	unsigned long at[16];
	unsigned int i, n;
	char name[64];

	n = stack_trace_save_regs(regs, at, ARRAY_SIZE(at), 0);
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%ps", (void *)at[i]);
		/* More than a page comes from elsewhere then. */
		if (kmem_cache_size(s) > PAGE_SIZE && str_has_prefix(name, "__kvmalloc_node"))
			return true;
		if (str_has_prefix(name, "devlink_remove_symlinks") ||
		    str_has_prefix(name, "clk_core_populate_parent_map") ||
		    str_has_prefix(name, "__of_add_property_sysfs") ||
		    str_has_prefix(name, "__pcs_replace_empty_main") ||
		    str_has_prefix(name, "alloc_vmap_area"))
			return true;
		/* Below it are the entry and the allocator */
		if (i == 2 && str_has_prefix(name, "__clk_register") &&
		    kmem_cache_size(s) < 256)
			return true;
	}

	return false;
}

/* The page is one that the slab allocator cuts into objects. */
static bool ppe_test_fail_slab(struct pt_regs *regs)
{
	unsigned long at[16];
	unsigned int i, n;
	char name[64];

	n = stack_trace_save_regs(regs, at, ARRAY_SIZE(at), 0);
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%ps", (void *)at[i]);
		if (strstr(name, "kmalloc_large"))
			return false;
	}

	return true;
}

/* A call that the driver has made, however far down */
static bool ppe_test_fail_ours(const unsigned long *at, unsigned int n)
{
	unsigned int i;
	char name[64];

	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%ps", (void *)at[i]);
		if (str_has_prefix(name, "ppe_test") ||
		    str_has_prefix(name, "ppe_model"))
			return false;
		if (str_has_prefix(name, "ppe_"))
			return true;
	}

	return false;
}

/* Somebody above has called a function for this. */
static bool ppe_test_fail_below(struct pt_regs *regs, const char *who)
{
	unsigned long at[32];
	unsigned int i, n;
	char name[64];

	n = stack_trace_save_regs(regs, at, ARRAY_SIZE(at), 0);
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%ps", (void *)at[i]);
		if (str_has_prefix(name, who))
			return true;
	}

	return false;
}

/* A call from a place, callers included, that has not failed before */
static bool ppe_test_site_new(struct ppe_test_fail *f, struct pt_regs *regs)
{
	unsigned long at[32];
	unsigned int i, n;
	u32 site;

	n = stack_trace_save_regs(regs, at, ARRAY_SIZE(at), 0);
	if (f->sites->driver && !ppe_test_fail_ours(at, n))
		return false;
	site = jhash(at, n * sizeof(at[0]), 0);
	for (i = 0; i < f->sites->num; i++)
		if (f->sites->site[i] == site)
			return false;
	if (i == ARRAY_SIZE(f->sites->site))
		return false;
	f->sites->site[f->sites->num++] = site;
	memcpy(f->at, at, min(n, ARRAY_SIZE(f->at)) * sizeof(at[0]));

	return f->flags != 1 || !ppe_test_fail_spares(regs);
}

static int ppe_test_fail_enter(struct kprobe *kp, struct pt_regs *regs)
{
	struct ppe_test_fail *f = container_of(kp, struct ppe_test_fail, kp);
	gfp_t flags;
	int n;

	if (f->seen) {
		f->seen(f, regs);
		return 0;
	}
	if (!READ_ONCE(f->on) ||
	    (f->under ? !ppe_test_fail_below(regs, f->under) :
	     in_serving_softirq() ? !!f->task : current != f->task))
		return 0;
	flags = f->flags < 0 ? 0 : regs_get_kernel_argument(regs, f->flags);
	if (flags & __GFP_NOFAIL)
		return 0;
	/* The DMA debugging turns itself off when its tree gets no memory. */
	if (f->flags == 1 && !(flags & __GFP_DIRECT_RECLAIM) &&
	    regs_get_kernel_argument(regs, 0) ==
	    (unsigned long)radix_tree_node_cachep &&
	    !ppe_test_fail_below(regs, "__xa_insert"))
		return 0;
	/* The slab allocator's own pages are PPE_TEST_SLAB's. */
	if (f->pages && regs_get_kernel_argument(regs, 0) & __GFP_COMP &&
	    ppe_test_fail_slab(regs))
		return 0;
	if (f->sites && !atomic_read(&f->hits) && !ppe_test_site_new(f, regs))
		return 0;
	if (f->flags == 1 && atomic_read(&f->left) > -(s64)f->num && ppe_test_fail_spares(regs))
		return 0;
	n = atomic_dec_return(&f->left);
	if (n >= 0 || -(s64)n > f->num)
		return 0;

	if (atomic_inc_return(&f->hits) == 1 && !f->sites)
		stack_trace_save_regs(regs, f->at, ARRAY_SIZE(f->at), 0);
	regs_set_return_value(regs, f->ret);
	override_function_with_return(regs);

	return 1;
}

/* A probe with this handler is not turned into a jump, which cannot return. */
static void ppe_test_fail_post(struct kprobe *kp, struct pt_regs *regs,
			       unsigned long flags)
{
}

static const struct {
	const char *name;
	unsigned long ret;
	int flags;
} ppe_test_fault_at[] = {
	[PPE_TEST_SLAB] = { "should_failslab", -ENOMEM, 1 },
	[PPE_TEST_PAGE] = { "should_fail_alloc_page", true, 0 },
	[PPE_TEST_MAP] = { "dma_map_page_attrs", DMA_MAPPING_ERROR, -1 },
	[PPE_TEST_SLEEP] = { "msleep", 0, -1 },
	[PPE_TEST_SYNC] = { "__dma_sync_single_for_device", 0, -1 },
};

/**
 * ppe_test_fail_start() - have calls of a function fail
 * @test: the test, which is skipped if the kernel cannot do this
 * @f: state, until ppe_test_fail_stop()
 * @what: the function
 * @softirq: count the calls of the softirqs and not those of this task
 * @after: calls that go well before
 * @num: calls that fail then
 */
void ppe_test_fail_start(struct kunit *test, struct ppe_test_fail *f,
			 enum ppe_test_fault what, bool softirq,
			 unsigned int after, unsigned int num)
{
	ppe_test_fail_next(test, f, what, NULL, softirq, after, num);
}

/**
 * ppe_test_fail_next() - have calls of a function fail, from a new place on
 * @test: the test, which is skipped if the kernel cannot do this
 * @f: state, until ppe_test_fail_stop()
 * @what: the function
 * @sites: places that failed before, NULL to count calls only
 * @softirq: count the calls of the softirqs and not those of this task
 * @after: calls that go well before
 * @num: calls that fail then
 */
void ppe_test_fail_next(struct kunit *test, struct ppe_test_fail *f,
			enum ppe_test_fault what, struct ppe_test_sites *sites,
			bool softirq, unsigned int after, unsigned int num)
{
	memset(f, 0, sizeof(*f));
	f->sites = sites;
	f->kp.symbol_name = ppe_test_fault_at[what].name;
	f->kp.pre_handler = ppe_test_fail_enter;
	f->kp.post_handler = ppe_test_fail_post;
	f->ret = ppe_test_fault_at[what].ret;
	f->flags = ppe_test_fault_at[what].flags;
	f->task = softirq ? NULL : current;
	f->num = num;
	atomic_set(&f->left, after);
	f->pages = what == PPE_TEST_PAGE;
	KUNIT_ASSERT_EQ(test, register_kprobe(&f->kp), 0);
	WRITE_ONCE(f->on, true);
}

/**
 * ppe_test_fail_under() - have all calls fail that another function makes
 * @test: the test
 * @f: state, until ppe_test_fail_stop()
 * @what: function that fails
 * @name: the one that calls it, not always directly, in any context
 */
void ppe_test_fail_under(struct kunit *test, struct ppe_test_fail *f,
			 enum ppe_test_fault what, const char *name)
{
	memset(f, 0, sizeof(*f));
	f->under = name;
	f->kp.symbol_name = ppe_test_fault_at[what].name;
	f->kp.pre_handler = ppe_test_fail_enter;
	f->kp.post_handler = ppe_test_fail_post;
	f->ret = ppe_test_fault_at[what].ret;
	f->flags = ppe_test_fault_at[what].flags;
	f->num = UINT_MAX;
	KUNIT_ASSERT_EQ(test, register_kprobe(&f->kp), 0);
	WRITE_ONCE(f->on, true);
}

/* Have every call of a function looked at, until ppe_test_fail_stop(). */
void ppe_test_watch(struct kunit *test, struct ppe_test_fail *f,
		    enum ppe_test_fault what,
		    void (*seen)(struct ppe_test_fail *f, struct pt_regs *regs))
{
	memset(f, 0, sizeof(*f));
	f->kp.symbol_name = ppe_test_fault_at[what].name;
	f->kp.pre_handler = ppe_test_fail_enter;
	f->seen = seen;
	KUNIT_ASSERT_EQ(test, register_kprobe(&f->kp), 0);
}

/* Where the driver called for what it did not get the first time, for the message */
void *ppe_test_fail_place(const struct ppe_test_fail *f)
{
	unsigned int i;
	char name[64];

	for (i = 0; i < ARRAY_SIZE(f->at) && f->at[i]; i++) {
		snprintf(name, sizeof(name), "%ps", (void *)f->at[i]);
		if (str_has_prefix(name, "ppe_") && !str_has_prefix(name, "ppe_test"))
			return (void *)f->at[i];
	}

	return NULL;
}

/* Returns how many calls failed. */
unsigned int ppe_test_fail_stop(struct ppe_test_fail *f)
{
	WRITE_ONCE(f->on, false);
	unregister_kprobe(&f->kp);

	return atomic_read(&f->hits);
}
#endif

/* Clocks */

static struct ppe_test_clk *to_ppe_test_clk(struct clk_hw *hw)
{
	return container_of(hw, struct ppe_test_clk, hw);
}

static int ppe_test_clk_enable(struct clk_hw *hw)
{
	struct ppe_test_clk *clk = to_ppe_test_clk(hw);
	unsigned int i = clk - clk->board->clk;

	if (clk->dead)
		return -EIO;
	/* Those of the DMA engine say that they are off as long as it is in reset. */
	if ((i == 4 || i == 5) && clk->board->asserted & BIT(1))
		return -EBUSY;
	clk->on++;

	return 0;
}

static void ppe_test_clk_disable(struct clk_hw *hw)
{
	to_ppe_test_clk(hw)->on--;
}

/* The lane a gate of a port has its clock from, or -1 for the crystal */
int ppe_test_gate_lane(const struct ppe_test_clk *gate)
{
	unsigned int port = (gate - gate->board->clk) / 8;

	switch (gate[2].from) {
	case PPE_TEST_LANE:
		return port < 5 ? 0 : port - 4;
	case PPE_TEST_LANE0:
		return 0;
	default:
		return -1;
	}
}

/*
 * A gate opens and closes, and an open one changes its source, only while its
 * clock runs. The clock controller's driver warns if it does not.
 */
bool ppe_test_gate_runs(const struct ppe_test_clk *gate)
{
	int lane = ppe_test_gate_lane(gate);

	return lane < 0 || !(gate->board->lanes_off & BIT(lane));
}

static int ppe_test_gate_enable(struct clk_hw *hw)
{
	struct ppe_test_clk *gate = to_ppe_test_clk(hw);

	if (!ppe_test_gate_runs(gate)) {
		gate->board->stuck++;
		return -EBUSY;
	}

	return ppe_test_clk_enable(hw);
}

static void ppe_test_gate_disable(struct clk_hw *hw)
{
	struct ppe_test_clk *gate = to_ppe_test_clk(hw);

	gate->board->stuck += !ppe_test_gate_runs(gate);
	ppe_test_clk_disable(hw);
}

static void ppe_test_gen_from(struct ppe_test_clk *gen, u8 from)
{
	struct ppe_test_clk *gate = gen - 2;

	if (gen->from != from && (gate->on || gate->open))
		gen->board->stuck += !ppe_test_gate_runs(gate);
	gen->from = from;
}

static unsigned long ppe_test_clk_rate(struct clk_hw *hw, unsigned long parent)
{
	return to_ppe_test_clk(hw)->rate;
}

/*
 * A rate of a generator and the sources it can come from, each with a divider
 * in halves. The tables are those of the ports in gcc-ipq8074.c and
 * gcc-ipq6018.c. A rate of 0 is that of the crystal.
 */
struct ppe_test_gen {
	u32 rate;
	struct {
		u8 from;
		u8 halves;
	} conf[3];
};

static const struct ppe_test_gen ppe_test_gen_shared[] = {
	{ 0, { { PPE_TEST_XO, 2 } } },
	{ 25000000, { { PPE_TEST_LANE, 10 } } },
	{ 125000000, { { PPE_TEST_LANE, 2 } } },
	{}
};

static const struct ppe_test_gen ppe_test_gen_own[] = {
	{ 0, { { PPE_TEST_XO, 2 } } },
	{ 25000000, { { PPE_TEST_LANE, 25 }, { PPE_TEST_LANE, 10 },
		      { PPE_TEST_LANE0, 10 } } },
	{ 78125000, { { PPE_TEST_LANE, 8 } } },
	{ 125000000, { { PPE_TEST_LANE, 5 }, { PPE_TEST_LANE, 2 },
		       { PPE_TEST_LANE0, 2 } } },
	{ 156250000, { { PPE_TEST_LANE, 4 } } },
	{ 312500000, { { PPE_TEST_LANE, 2 } } },
	{}
};

/* The rate a generator takes for another one, and how it makes it */
static const struct ppe_test_gen *ppe_test_gen_find(struct clk_hw *hw,
						    unsigned long rate,
						    unsigned int *conf)
{
	const struct ppe_test_gen *g = to_ppe_test_clk(hw)->gen;
	unsigned long best = ULONG_MAX, xo;
	struct clk_hw *from;
	unsigned int i;

	xo = clk_hw_get_rate(clk_hw_get_parent_by_index(hw, PPE_TEST_XO));
	*conf = 0;
	if (rate <= xo)
		return g;
	while (g->rate < rate && g[1].conf[0].halves)
		g++;
	for (i = 0; i < ARRAY_SIZE(g->conf) && g->conf[i].halves; i++) {
		unsigned long diff;

		from = clk_hw_get_parent_by_index(hw, g->conf[i].from);
		if (!from)
			continue;
		diff = abs_diff(mult_frac(clk_hw_get_rate(from), 2UL,
					  g->conf[i].halves),
				(unsigned long)g->rate);
		if (diff < best) {
			best = diff;
			*conf = i;
		}
	}

	return g;
}

static int ppe_test_gen_determine(struct clk_hw *hw,
				  struct clk_rate_request *req)
{
	const struct ppe_test_gen *g;
	unsigned int i;

	g = ppe_test_gen_find(hw, req->rate, &i);
	req->best_parent_hw = clk_hw_get_parent_by_index(hw, g->conf[i].from);
	if (!req->best_parent_hw)
		return -EINVAL;
	req->best_parent_rate = clk_hw_get_rate(req->best_parent_hw);
	req->rate = g->rate ?: req->best_parent_rate;

	return 0;
}

static int ppe_test_gen_set_rate(struct clk_hw *hw, unsigned long rate,
				 unsigned long parent)
{
	struct ppe_test_clk *clk = to_ppe_test_clk(hw);
	const struct ppe_test_gen *g;
	unsigned int i;

	g = ppe_test_gen_find(hw, rate, &i);
	ppe_test_gen_from(clk, g->conf[i].from);
	clk->div = g->conf[i].halves;

	return 0;
}

static int ppe_test_gen_set_both(struct clk_hw *hw, unsigned long rate,
				 unsigned long parent, u8 index)
{
	return ppe_test_gen_set_rate(hw, rate, parent);
}

static int ppe_test_gen_set_parent(struct clk_hw *hw, u8 i)
{
	ppe_test_gen_from(to_ppe_test_clk(hw), i);

	return 0;
}

static u8 ppe_test_gen_get_parent(struct clk_hw *hw)
{
	return to_ppe_test_clk(hw)->from;
}

static unsigned long ppe_test_gen_rate(struct clk_hw *hw, unsigned long parent)
{
	return mult_frac(parent, 2, to_ppe_test_clk(hw)->div);
}

/* The divider behind it, of four bits */
static int ppe_test_div_determine(struct clk_hw *hw,
				  struct clk_rate_request *req)
{
	if (to_ppe_test_clk(hw)->stuck)
		return -EINVAL;

	return divider_determine_rate(hw, req, NULL, 4,
				      CLK_DIVIDER_ROUND_CLOSEST);
}

/*
 * divider_get_val() divides by the rate. An ARM core takes 0 for the result of
 * a division by 0, and the divider is left at the largest there is.
 */
static int ppe_test_div_set_rate(struct clk_hw *hw, unsigned long rate,
				 unsigned long parent)
{
	struct ppe_test_clk *clk = to_ppe_test_clk(hw);

	if (!rate) {
		clk->board->by_zero++;
		clk->div = 16;
		return 0;
	}
	clk->div = divider_get_val(rate, parent, NULL, 4,
				   CLK_DIVIDER_ROUND_CLOSEST) + 1;

	return 0;
}

static unsigned long ppe_test_div_rate(struct clk_hw *hw, unsigned long parent)
{
	return DIV_ROUND_UP(parent, to_ppe_test_clk(hw)->div);
}

static const struct clk_ops ppe_test_fixed_ops = {
	.enable		= ppe_test_clk_enable,
	.disable	= ppe_test_clk_disable,
	.recalc_rate	= ppe_test_clk_rate,
};

static const struct clk_ops ppe_test_gate_ops = {
	.enable		= ppe_test_gate_enable,
	.disable	= ppe_test_gate_disable,
};

static const struct clk_ops ppe_test_div_ops = {
	.determine_rate	= ppe_test_div_determine,
	.set_rate	= ppe_test_div_set_rate,
	.recalc_rate	= ppe_test_div_rate,
};

static const struct clk_ops ppe_test_gen_ops = {
	.determine_rate	= ppe_test_gen_determine,
	.set_rate	= ppe_test_gen_set_rate,
	.set_rate_and_parent = ppe_test_gen_set_both,
	.set_parent	= ppe_test_gen_set_parent,
	.get_parent	= ppe_test_gen_get_parent,
	.recalc_rate	= ppe_test_gen_rate,
};

static void ppe_test_clk_add(struct ppe_test_hw *hw, struct ppe_test_clk *clk,
			     const char *name, const struct clk_ops *ops,
			     const struct clk_parent_data *parents, u8 num,
			     u32 rate)
{
	struct clk_init_data init = {
		.name = name,
		.ops = ops,
		.parent_data = parents,
		.num_parents = num,
		.flags = ops == &ppe_test_gate_ops || ops == &ppe_test_div_ops ?
			 CLK_SET_RATE_PARENT : 0,
	};

	clk->board = hw;
	clk->hw.init = &init;
	clk->rate = rate;
	KUNIT_ASSERT_EQ(hw->test, clk_hw_register_kunit(hw->test, hw->dev,
							&clk->hw), 0);
}

/* The clock of one direction of a port: a generator, a divider and a gate */
static void ppe_test_path_add(struct ppe_test_hw *hw, unsigned int port,
			      unsigned int dir)
{
	struct ppe_test_clk *gate = &hw->clk[8 * port + 1 + 3 * dir];
	const char *way = dir ? "tx" : "rx";
	/* Port 5 can have a lane of two PCS. */
	const struct clk_parent_data from[] = {
		[PPE_TEST_XO] = { .hw = &hw->clk[6].hw },
		[PPE_TEST_LANE] = {
			.name = ppe_test_name(hw->test, "ppe-lane%u_%s",
					      port < 5 ? 0 : port - 4, way),
		},
		[PPE_TEST_LANE0] = {
			.name = ppe_test_name(hw->test, "ppe-lane0_%s", way),
		},
	};
	const struct clk_parent_data gen = { .hw = &gate[2].hw };
	const struct clk_parent_data div = { .hw = &gate[1].hw };

	/* As a boot loader leaves it */
	gate[2].gen = port < 5 ? ppe_test_gen_shared : ppe_test_gen_own;
	gate[2].from = PPE_TEST_LANE;
	gate[2].div = 2;
	gate[1].div = 1;
	ppe_test_clk_add(hw, &gate[2],
			 ppe_test_name(hw->test, "port%u-%s-gen", port, way),
			 &ppe_test_gen_ops, from, port == 5 ? 3 : 2, 0);
	ppe_test_clk_add(hw, &gate[1],
			 ppe_test_name(hw->test, "port%u-%s-div", port, way),
			 &ppe_test_div_ops, &gen, 1, 0);
	ppe_test_clk_add(hw, &gate[0],
			 ppe_test_name(hw->test, "port%u-%s", port, way),
			 &ppe_test_gate_ops, &div, 1, 0);
}

static void ppe_test_clks_init(struct ppe_test_hw *hw)
{
	const u32 xo = hw->soc == &ppe_soc_ipq6018 ? 24000000 : 19200000;
	const u32 rate[] = {
		300000000, 100000000, 300000000, 300000000, 300000000, 100000000,
		xo, 25000000,
	};
	struct kunit *test = hw->test;
	struct device_node *np;
	unsigned int i, j;

	hw->clks = kunit_kzalloc(test, struct_size(hw->clks, hws, PPE_TEST_CLKS),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw->clks);
	hw->clks->num = PPE_TEST_CLKS;
	for (i = 0; i < PPE_TEST_CLKS; i++)
		hw->clks->hws[i] = ERR_PTR(-ENOENT);

	for (i = 0; i < 8; i++) {
		ppe_test_clk_add(hw, &hw->clk[i], ppe_test_name(test, "clk%u", i),
				 &ppe_test_fixed_ops, NULL, 0, rate[i]);
		hw->clks->hws[i] = &hw->clk[i].hw;
	}
	for (i = 1; i <= 6; i++) {
		ppe_test_clk_add(hw, &hw->clk[8 * i],
				 ppe_test_name(test, "mac%u", i),
				 &ppe_test_fixed_ops, NULL, 0, 300000000);
		hw->clks->hws[8 * i] = &hw->clk[8 * i].hw;
		ppe_test_path_add(hw, i, 0);
		ppe_test_path_add(hw, i, 1);
		/* A tree names the gates. One that is wrong can name the others. */
		for (j = 1; j < 7; j++)
			hw->clks->hws[8 * i + j] = &hw->clk[8 * i + j].hw;
	}
	for (i = PPE_TEST_CLK_LANE; i <= PPE_TEST_CLK_REF; i++) {
		ppe_test_clk_add(hw, &hw->clk[i], ppe_test_name(test, "clk%u", i),
				 &ppe_test_fixed_ops, NULL, 0, 50000000);
		hw->clks->hws[i] = &hw->clk[i].hw;
	}

	np = of_get_child_by_name(hw->root, "clocks");
	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	KUNIT_ASSERT_EQ(test, of_clk_add_hw_provider_kunit(test, np,
							   of_clk_hw_onecell_get,
							   hw->clks), 0);
}

/* Resets: 0 the switch, 1 the DMA engine, then the ports', then the lanes' */

static struct ppe_test_hw *rst_to_hw(struct reset_controller_dev *rst)
{
	return container_of(rst, struct ppe_test_hw, rst);
}

static int ppe_test_assert(struct reset_controller_dev *rst, unsigned long id)
{
	struct ppe_test_hw *hw = rst_to_hw(rst);
	unsigned int i;

	if (hw->rst_fail & BIT(id))
		return -EIO;
	if (id >= PPE_TEST_RST_LANE) {
		if (hw->lane_reset && !(hw->asserted & BIT(id)))
			hw->lane_reset(hw, id - PPE_TEST_RST_LANE, true);
		hw->asserted |= BIT(id);
		return 0;
	}
	hw->asserted |= BIT(id);
	if (!hw->m)
		return 0;
	if (id == 1) {
		ppe_model_edma_reset(hw->m);
		WRITE_ONCE(hw->m->edma.off, true);
	}
	for (i = 0x40; id > 1 && i <= 0xf0; i += 4)
		ppe_model_poke(hw->m, PPE_GMAC_MIB(id - 1, i), 0);
	for (i = 0x814; id > 5 && id - 6 < hw->ppe->soc->xgmacs && i <= 0x9a8;
	     i += 4)
		ppe_model_poke(hw->m, PPE_XGMAC_MIB(id - 1, i), 0);

	return 0;
}

static int ppe_test_deassert(struct reset_controller_dev *rst, unsigned long id)
{
	struct ppe_test_hw *hw = rst_to_hw(rst);

	if (hw->rst_stay & BIT(id))
		return -EIO;
	if (id >= PPE_TEST_RST_LANE && hw->lane_reset && hw->asserted & BIT(id))
		hw->lane_reset(hw, id - PPE_TEST_RST_LANE, false);
	hw->asserted &= ~BIT(id);
	if (id == 1 && hw->m)
		WRITE_ONCE(hw->m->edma.off, false);

	return 0;
}

static const struct reset_control_ops ppe_test_rst_ops = {
	.assert		= ppe_test_assert,
	.deassert	= ppe_test_deassert,
};

KUNIT_DEFINE_ACTION_WRAPPER(ppe_test_rst_del, reset_controller_unregister,
			    struct reset_controller_dev *);

static void ppe_test_rst_init(struct ppe_test_hw *hw)
{
	struct device_node *np = of_get_child_by_name(hw->root, "resets");
	struct kunit *test = hw->test;

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	/* No device has this node, and a consumer would wait for one. */
	fwnode_dev_initialized(of_fwnode_handle(np), true);
	hw->rst.ops = &ppe_test_rst_ops;
	hw->rst.owner = THIS_MODULE;
	hw->rst.of_node = np;
	hw->rst.nr_resets = PPE_TEST_RST_LANE + 2 * PPE_TEST_PCS;
	KUNIT_ASSERT_EQ(test, reset_controller_register(&hw->rst), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_rst_del,
							&hw->rst), 0);
}

/* Interrupts */

static void ppe_test_irq_fire(struct irq_work *work)
{
	struct ppe_test_irq *i = container_of(work, struct ppe_test_irq, work);

	generic_handle_domain_irq(i->domain, i->hwirq);
}

static int ppe_test_irq_affinity(struct irq_data *d, const struct cpumask *mask,
				 bool force)
{
	struct ppe_test_irq *i = irq_data_get_irq_chip_data(d);

	WRITE_ONCE(i->cpu, cpumask_first_and(mask, cpu_online_mask));
	irq_data_update_effective_affinity(d, cpumask_of(i->cpu));

	return IRQ_SET_MASK_OK_DONE;
}

static void ppe_test_irq_nothing(struct irq_data *d)
{
}

static struct irq_chip ppe_test_irq_chip = {
	.name			= "ppe-test",
	.irq_mask		= ppe_test_irq_nothing,
	.irq_unmask		= ppe_test_irq_nothing,
	.irq_set_affinity	= ppe_test_irq_affinity,
};

static int ppe_test_irq_map(struct irq_domain *d, unsigned int virq,
			    irq_hw_number_t hwirq)
{
	struct ppe_test_hw *hw = d->host_data;

	irq_set_chip_data(virq, &hw->irq[hwirq]);
	irq_set_chip_and_handler(virq, &ppe_test_irq_chip, handle_simple_irq);

	return 0;
}

static const struct irq_domain_ops ppe_test_irq_ops = {
	.map	= ppe_test_irq_map,
	.xlate	= irq_domain_xlate_onecell,
};

static void ppe_test_irq(void *data, enum ppe_model_irq kind, unsigned int ring)
{
	struct ppe_test_hw *hw = data;
	struct ppe_test_irq *i;

	i = &hw->irq[kind == PPE_MODEL_IRQ_MISC ? PPE_TEST_IRQ_MISC :
		     kind == PPE_MODEL_IRQ_RX ? PPE_TEST_IRQ_RX + ring : ring];
	atomic_inc(&hw->raised);
	irq_work_queue_on(&i->work, READ_ONCE(i->cpu));
}

/* Frames for a port are in front of the driver. A softirq hands them over. */
static bool ppe_test_queued(struct ppe_test_hw *hw)
{
	const unsigned long soon = BIT(__QDISC_STATE_SCHED) | BIT(__QDISC_STATE_MISSED);
	unsigned int p, i;

	/* They stay there while the engine takes none. */
	if (!hw->ppe || hw->m->edma.hold || hw->m->edma.no_tx)
		return false;

	guard(rcu)();

	for (p = 1; p < PPE_PORTS; p++) {
		struct net_device *dev = hw->ppe->ports[p];

		if (!dev || !netif_running(dev))
			continue;
		for (i = 0; i < dev->real_num_tx_queues; i++) {
			struct Qdisc *q = rcu_dereference(netdev_get_tx_queue(dev, i)->qdisc);

			if (qdisc_qlen_sum(q) || qdisc_is_running(q) ||
			    READ_ONCE(q->state) & soon)
				return true;
		}
	}

	return false;
}

/*
 * Timers on the first and on the last core that have nothing to do with the driver. A guest
 * can stand still, on one core alone, while the PC has much to do or its console cannot be
 * written. They tell that from a driver that does.
 */
static struct ppe_test_beat {
	struct hrtimer timer;
	u64 last;
	u64 longest;
} ppe_test_beats[2];

static enum hrtimer_restart ppe_test_beat(struct hrtimer *timer)
{
	struct ppe_test_beat *b = container_of(timer, struct ppe_test_beat, timer);
	u64 now = ktime_get_ns();

	WRITE_ONCE(b->longest, max(READ_ONCE(b->longest), now - b->last));
	WRITE_ONCE(b->last, now);
	hrtimer_forward_now(timer, ms_to_ktime(1));

	return HRTIMER_RESTART;
}

static void ppe_test_beat_start(void *data)
{
	struct ppe_test_beat *b = data;

	b->last = ktime_get_ns();
	hrtimer_start(&b->timer, ms_to_ktime(1), HRTIMER_MODE_REL_PINNED_HARD);
}

static void ppe_test_beats_stop(void *data)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_test_beats); i++)
		hrtimer_cancel(&ppe_test_beats[i].timer);
}

/**
 * ppe_test_beats_start() - watch until the end of a test whether the guest stands still
 * @test: the test
 */
void ppe_test_beats_start(struct kunit *test)
{
	const unsigned int cpus[] = {
		cpumask_first(cpu_online_mask), cpumask_last(cpu_online_mask),
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_test_beats); i++) {
		ppe_test_beats[i].longest = 0;
		hrtimer_setup(&ppe_test_beats[i].timer, ppe_test_beat, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL_PINNED_HARD);
		smp_call_function_single(cpus[i], ppe_test_beat_start, &ppe_test_beats[i], true);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_beats_stop, NULL), 0);
}

/**
 * ppe_test_stood() - how long did the guest stand still?
 *
 * Return: the longest time without a timer on one of the two cores since the last call, in
 * microseconds. That is about 1000 when nothing is wrong.
 */
unsigned int ppe_test_stood(void)
{
	u64 longest = 0, last;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_test_beats); i++) {
		last = READ_ONCE(ppe_test_beats[i].last);
		longest = max3(longest, xchg(&ppe_test_beats[i].longest, 0),
			       ktime_get_ns() - last);
	}

	return div_u64(longest, NSEC_PER_USEC);
}

/* napi_synchronize() sleeps two ticks at a time, and nearly every frame waits for a poll. */
static void ppe_test_napi_sync(struct napi_struct *napi)
{
	while (test_bit(NAPI_STATE_SCHED, &napi->state))
		usleep_range(20, 50);
	/* Pairs with the end of the poll, as in napi_synchronize() */
	smp_mb();
}

/*
 * A poll gives its NAPI back before it allows the next interrupt, and its core can stand
 * still in between. Nobody hears of what has come by then. A poll is a reader of RCU.
 */
static void ppe_test_poll_sync(struct ppe_test_hw *hw, struct napi_struct *napi, u32 mask)
{
	ppe_test_napi_sync(napi);
	if (!READ_ONCE(*ppe_model_reg(hw->m, mask)))
		synchronize_rcu_expedited();
}

/* Interrupts that were raised are handled, and their polls have run. */
void ppe_test_hw_sync(struct ppe_test_hw *hw)
{
	struct net_device *dev = dev_get_by_name(&init_net, "ppe-in0");
	unsigned long end = jiffies + 2 * HZ;
	unsigned int i, looks = 0;
	struct napi_struct *napi;
	bool busy;
	int irqs;

	/* A poll that ends can raise the next interrupt. */
	do {
		irqs = atomic_read(&hw->raised);
		for (i = 0; i < PPE_TEST_IRQS; i++)
			irq_work_sync(&hw->irq[i].work);
		/* One that is off is never idle. */
		for (i = 0; hw->ppe->edma->users && i < PPE_RX_RINGS; i++)
			ppe_test_poll_sync(hw, &hw->ppe->edma->rxq[i].napi,
					   EDMA_RXDESC_INT(hw->ppe->edma->rxq[i].desc_id) +
					   EDMA_INT_MASK);
		for (i = 0; hw->ppe->edma->users && i < PPE_TX_RINGS; i++)
			if (hw->ppe->edma->txq[i])
				ppe_test_poll_sync(hw, &hw->ppe->edma->txq[i]->napi,
						   hw->soc->edma.txint + i * 0x1000 +
						   EDMA_INT_MASK);
		/* What a poll has handed to ppe-in0 is polled there. */
		if (dev && netif_running(dev))
			list_for_each_entry(napi, &dev->napi_list, dev_list)
				ppe_test_napi_sync(napi);
		/* What a poll has forwarded may wait for a queue that had stopped. */
		busy = ppe_test_queued(hw);
		if (busy)
			usleep_range(50, 100);
	} while ((busy || irqs != atomic_read(&hw->raised)) &&
		 (looks++ < 1000 || time_before(jiffies, end)));
	dev_put(dev);
}

static void ppe_test_irqs_del(void *data)
{
	struct ppe_test_hw *hw = data;
	unsigned int i;

	for (i = 0; i < PPE_TEST_IRQS; i++) {
		irq_work_sync(&hw->irq[i].work);
		irq_dispose_mapping(irq_find_mapping(hw->irqs, i));
	}
	irq_domain_remove(hw->irqs);
}

static void ppe_test_irqs_init(struct ppe_test_hw *hw)
{
	struct device_node *np = of_get_child_by_name(hw->root, "interrupts");
	struct kunit *test = hw->test;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	fwnode_dev_initialized(of_fwnode_handle(np), true);
	hw->irqs = irq_domain_create_linear(of_fwnode_handle(np), PPE_TEST_IRQS,
					    &ppe_test_irq_ops, hw);
	KUNIT_ASSERT_NOT_NULL(test, hw->irqs);
	for (i = 0; i < PPE_TEST_IRQS; i++) {
		hw->irq[i].work = IRQ_WORK_INIT_HARD(ppe_test_irq_fire);
		hw->irq[i].domain = hw->irqs;
		hw->irq[i].hwirq = i;
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_irqs_del,
							hw), 0);
}

/* PCS */

static void ppe_test_pcs_get_state(struct phylink_pcs *pcs, unsigned int mode,
				   struct phylink_link_state *state)
{
	struct ppe_test_pcs *p = container_of(pcs, struct ppe_test_pcs, pcs);

	state->link = p->state.link;
	state->speed = p->state.speed;
	state->duplex = p->state.duplex;
	state->pause = p->state.pause;
	state->an_complete = true;
}

static int ppe_test_pcs_config(struct phylink_pcs *pcs, unsigned int mode,
			       phy_interface_t interface,
			       const unsigned long *advertising, bool pause)
{
	return 0;
}

static void ppe_test_pcs_restart(struct phylink_pcs *pcs)
{
}

static const struct phylink_pcs_ops ppe_test_pcs_ops = {
	.pcs_get_state	= ppe_test_pcs_get_state,
	.pcs_config	= ppe_test_pcs_config,
	.pcs_an_restart	= ppe_test_pcs_restart,
};

static struct phylink_pcs *ppe_test_pcs_xlate(struct fwnode_reference_args *args,
					      void *data)
{
	struct ppe_test_pcs *p = data;

	if (!args->nargs)
		return &p->pcs;

	return args->args[0] < PPE_TEST_PCS_CHANNELS ? &p[args->args[0]].pcs :
						       ERR_PTR(-EINVAL);
}

static void ppe_test_pcs_del(void *provider)
{
	fwnode_pcs_del_provider(provider);
}

/* Stand-ins for the lanes. The driver of the real ones has its own tests. */
static void ppe_test_pcs_init(struct ppe_test_hw *hw)
{
	struct kunit *test = hw->test;
	unsigned int i, j;

	for (i = 0; i < PPE_TEST_PCS; i++) {
		struct device_node *np;
		void *provider;

		for (j = 0; j < 2; j++)
			ppe_test_clk_add(hw, &hw->pcs_clk[i][j],
					 ppe_test_name(test, "ppe-lane%u_%s", i,
						       j ? "tx" : "rx"),
					 &ppe_test_fixed_ops, NULL, 0, 125000000);

		np = of_get_child_by_name(hw->root, ppe_test_name(test, "pcs%u", i));
		KUNIT_ASSERT_NOT_NULL(test, np);
		of_node_put_kunit(test, np);
		fwnode_dev_initialized(of_fwnode_handle(np), true);
		for (j = 0; j < PPE_TEST_PCS_CHANNELS; j++) {
			unsigned long *modes = hw->pcs[i][j].pcs.supported_interfaces;

			hw->pcs[i][j].pcs.ops = &ppe_test_pcs_ops;
			__set_bit(PHY_INTERFACE_MODE_PSGMII, modes);
			__set_bit(PHY_INTERFACE_MODE_QSGMII, modes);
			__set_bit(PHY_INTERFACE_MODE_SGMII, modes);
			__set_bit(PHY_INTERFACE_MODE_1000BASEX, modes);
			__set_bit(PHY_INTERFACE_MODE_2500BASEX, modes);
			__set_bit(PHY_INTERFACE_MODE_USXGMII, modes);
			__set_bit(PHY_INTERFACE_MODE_10GBASER, modes);
		}
		provider = fwnode_pcs_add_provider(of_fwnode_handle(np),
						   ppe_test_pcs_xlate,
						   hw->pcs[i]);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, provider);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
								ppe_test_pcs_del,
								provider), 0);
	}
}

/* A gigabit PHY with EEE, whose link partner can do the same */

static u16 ppe_test_mmd_read(struct ppe_test_hw *hw)
{
	switch (hw->phy_mmd | (hw->phy[MII_MMD_CTRL] & 0x1f) << 11) {
	case MDIO_MMD_PCS << 11 | MDIO_PCS_EEE_ABLE:
	case MDIO_MMD_AN << 11 | MDIO_AN_EEE_LPABLE:
		return MDIO_EEE_100TX | MDIO_EEE_1000T;
	case MDIO_MMD_AN << 11 | MDIO_AN_EEE_ADV:
		return hw->eee_adv;
	default:
		return 0;
	}
}

static int ppe_test_mdio_read(struct mii_bus *bus, int addr, int reg)
{
	struct ppe_test_hw *hw = bus->priv;

	if (addr)
		return 0xffff;

	switch (reg) {
	case MII_BMSR:
		if (hw->phy_dead)
			return -EIO;
		if (hw->phy_neg) {
			hw->phy_neg = false;
			return BMSR_ANEGCAPABLE | BMSR_ESTATEN;
		}
		return BMSR_100FULL | BMSR_100HALF | BMSR_10FULL | BMSR_10HALF |
		       BMSR_ESTATEN | BMSR_ANEGCAPABLE | BMSR_ANEGCOMPLETE |
		       hw->phy[MII_BMSR];
	case MII_PHYSID1:
		return 0x1234;
	case MII_PHYSID2:
		return 0x5670;
	case MII_LPA:
		return hw->phy[MII_LPA];
	case MII_STAT1000:
		return LPA_1000FULL | LPA_1000LOCALRXOK | LPA_1000REMRXOK;
	case MII_ESTATUS:
		return ESTATUS_1000_TFULL;
	case MII_MMD_DATA:
		return hw->phy[MII_MMD_CTRL] & MII_MMD_CTRL_NOINCR ?
		       ppe_test_mmd_read(hw) : hw->phy_mmd;
	default:
		return hw->phy[reg];
	}
}

static int ppe_test_mdio_write(struct mii_bus *bus, int addr, int reg, u16 val)
{
	struct ppe_test_hw *hw = bus->priv;

	if (addr)
		return 0;

	if (reg == MII_BMCR) {
		hw->phy_neg = val & BMCR_ANRESTART;
		val &= ~(BMCR_RESET | BMCR_ANRESTART);
	}
	if (reg == MII_MMD_DATA) {
		if (!(hw->phy[MII_MMD_CTRL] & MII_MMD_CTRL_NOINCR))
			hw->phy_mmd = val;
		else if (hw->phy_mmd == MDIO_AN_EEE_ADV)
			hw->eee_adv = val;
		return 0;
	}
	if (reg != MII_BMSR)
		hw->phy[reg] = val;

	return 0;
}

static void ppe_test_mdio_del(void *data)
{
	struct mii_bus *bus = data;

	mdiobus_unregister(bus);
	mdiobus_free(bus);
}

static void ppe_test_mdio_init(struct ppe_test_hw *hw)
{
	struct device_node *np = of_get_child_by_name(hw->root, "mdio");
	struct kunit *test = hw->test;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);

	hw->phy[MII_LPA] = LPA_100FULL | LPA_100HALF | LPA_10FULL | LPA_10HALF |
			   LPA_PAUSE_CAP | LPA_LPACK | ADVERTISE_CSMA;
	hw->eee_adv = MDIO_EEE_100TX | MDIO_EEE_1000T;
	hw->bus = mdiobus_alloc();
	KUNIT_ASSERT_NOT_NULL(test, hw->bus);
	hw->bus->name = "ppe-test";
	hw->bus->read = ppe_test_mdio_read;
	hw->bus->write = ppe_test_mdio_write;
	hw->bus->priv = hw;
	hw->bus->parent = hw->dev;
	snprintf(hw->bus->id, MII_BUS_ID_SIZE, "ppe-test");
	ret = of_mdiobus_register(hw->bus, np);
	if (ret)
		mdiobus_free(hw->bus);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_mdio_del,
							hw->bus), 0);
}

/* The switch */

/* Runs in the probe where the driver first looks at the registers. */
static int ppe_test_state_init(struct ppe *ppe)
{
	struct ppe_test_hw *hw = kunit_get_current_test()->priv;
	unsigned int i;

	hw->m = ppe_model_create(ppe);
	if (!hw->m)
		return -ENOMEM;
	hw->ppe = ppe;
	for (i = 0; i < PPE_TBL_COUNT; i++)
		hw->tbl[i] = ppe->tbl[i].name;
	hw->m->edma.irq = ppe_test_irq;
	hw->m->edma.irq_data = hw;
	ppe->model = hw->m;
	ppe_tbl_load(ppe);
	if (hw->taken)
		KUNIT_EXPECT_GE(hw->test, ppe_res_get(ppe, PPE_RES_QUEUE, hw->taken, 1, "test"),
				0);

	return 0;
}

struct device_node *ppe_test_hw_node(struct ppe_test_hw *hw)
{
	struct device_node *np;

	for_each_child_of_node(hw->root, np)
		if (of_node_name_eq(np, "ethernet-switch") &&
		    strstarts(of_get_property(np, "compatible", NULL) + 5,
			      hw->soc->name))
			return np;

	return NULL;
}

/**
 * ppe_test_hw_probe() - bind the driver to the switch
 * @hw: the board
 *
 * Return: 0, or -ENODEV if the driver did not bind.
 */
int ppe_test_hw_probe(struct ppe_test_hw *hw)
{
	struct device_node *np = ppe_test_hw_node(hw);

	KUNIT_ASSERT_NOT_NULL(hw->test, np);
	hw->pdev = of_platform_device_create(np, NULL, hw->dev);
	of_node_put(np);
	KUNIT_ASSERT_NOT_NULL(hw->test, hw->pdev);

	return platform_get_drvdata(hw->pdev) ? 0 : -ENODEV;
}

/* The driver is gone, so it has left nothing behind. */
static void ppe_test_hw_left(struct ppe_test_hw *hw)
{
	struct kunit *test = hw->test;
	struct ppe_model *m = hw->m;
	unsigned int i;

	/* The rest is the lanes'. */
	for (i = 0; i < PPE_TEST_CLK_LANE; i++)
		KUNIT_EXPECT_EQ_MSG(test, hw->clk[i].on, 0, "clock %u", i);
	KUNIT_EXPECT_EQ(test, hw->stuck, 0);
	if (!m)
		return;

	KUNIT_EXPECT_EQ(test, m->torn, 0);
	KUNIT_EXPECT_EQ(test, m->unknown, 0);
	KUNIT_EXPECT_EQ(test, m->flush_bad, 0);
	KUNIT_EXPECT_EQ(test, m->sched_bad, 0);
	KUNIT_EXPECT_EQ(test, m->rule_bad, 0);
	for (i = 0; i < PPE_TBL_COUNT; i++)
		KUNIT_EXPECT_EQ_MSG(test, m->cleared[i], 0,
				    "%s loses what its reset sets",
				    hw->tbl[i]);
	KUNIT_EXPECT_EQ_MSG(test, m->edma.bad, 0, "%s", m->edma.why);
	ppe_model_destroy(m);
	hw->m = NULL;
	hw->ppe = NULL;
}

void ppe_test_hw_remove(struct ppe_test_hw *hw)
{
	if (!hw->pdev)
		return;

	of_platform_device_destroy(&hw->pdev->dev, NULL);
	hw->pdev = NULL;
	ppe_test_hw_left(hw);
}

/* The device stays. */
void ppe_test_hw_unbind(struct ppe_test_hw *hw)
{
	device_release_driver(&hw->pdev->dev);
	ppe_test_hw_left(hw);
}

/**
 * ppe_test_hw_bind() - bind the driver to its device again
 * @hw: the board, after ppe_test_hw_unbind()
 *
 * Return: 0, or -ENODEV if the driver did not bind.
 */
int ppe_test_hw_bind(struct ppe_test_hw *hw)
{
	return device_attach(&hw->pdev->dev) == 1 ? 0 : -ENODEV;
}

/* Device tree */

static void ppe_test_node_put(void *np)
{
	of_node_put(np);
}

/* A node below the switch, for as long as the test runs. */
struct device_node *ppe_test_node(struct ppe_test_hw *hw, const char *path)
{
	struct device_node *np = ppe_test_hw_node(hw), *at;
	struct kunit *test = hw->test;

	KUNIT_ASSERT_NOT_NULL(test, np);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_node_put,
							np), 0);
	if (!path)
		return np;
	at = of_find_node_opts_by_path(ppe_test_name(test, "%pOF/%s", np, path),
				       NULL);
	KUNIT_ASSERT_NOT_NULL_MSG(test, at, "%s", path);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_node_put,
							at), 0);

	return at;
}

/* A property as the overlay has it, or NULL if it has none of this name */
struct ppe_test_was {
	struct list_head list;
	struct device_node *np;
	const char *name;
	struct property *prop;
};

static void ppe_test_prop_note(struct ppe_test_hw *hw, struct device_node *np,
			       const char *name)
{
	struct ppe_test_was *was;

	list_for_each_entry(was, &hw->props, list)
		if (was->np == np && !strcmp(was->name, name))
			return;

	was = kunit_kzalloc(hw->test, sizeof(*was), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(hw->test, was);
	was->np = np;
	was->name = name;
	was->prop = of_find_property(np, name, NULL);
	list_add(&was->list, &hw->props);
}

/*
 * Undo all of ppe_test_prop(). An overlay can only be taken away with the very
 * properties it came with.
 */
void ppe_test_props_back(struct ppe_test_hw *hw)
{
	struct ppe_test_was *was, *next;

	list_for_each_entry_safe(was, next, &hw->props, list) {
		struct property *p = of_find_property(was->np, was->name, NULL);

		list_del(&was->list);
		if (p == was->prop)
			continue;
		if (p)
			KUNIT_EXPECT_EQ(hw->test, of_remove_property(was->np, p), 0);
		if (was->prop)
			KUNIT_EXPECT_EQ(hw->test,
					of_add_property(was->np, was->prop), 0);
	}
}

/**
 * ppe_test_prop() - give a node another property, until ppe_test_props_back()
 * @test: the test
 * @np: the node
 * @name: the property, there or not; a constant
 * @value: what it is to hold, or NULL to take it away
 * @len: length of @value
 */
void ppe_test_prop(struct kunit *test, struct device_node *np, const char *name,
		   const void *value, int len)
{
	struct property *p = of_find_property(np, name, NULL);

	ppe_test_prop_note(test->priv, np, name);
	if (!value) {
		if (p)
			KUNIT_ASSERT_EQ(test, of_remove_property(np, p), 0);
		return;
	}

	/* It belongs to the node from here on and goes with it. */
	p = kzalloc_obj(*p);
	KUNIT_ASSERT_NOT_NULL(test, p);
	p->name = kstrdup(name, GFP_KERNEL);
	p->value = kmemdup(value, len, GFP_KERNEL);
	p->length = len;
	of_property_set_flag(p, OF_DYNAMIC);
	if (!p->name || !p->value || of_update_property(np, p)) {
		kfree(p->name);
		kfree(p->value);
		kfree(p);
		KUNIT_FAIL_AND_ABORT(test, "%pOF: no other %s", np, name);
	}
}

static void ppe_test_dev_del(void *data)
{
	of_node_put(data);
}

/**
 * ppe_test_hw_setup() - make the board
 * @test: the test, whose parameter begins with a pointer to the chip
 * @lanes: with stand-ins for the lanes
 *
 * Return: the board, which is also the test's private data.
 */
struct ppe_test_hw *ppe_test_hw_setup(struct kunit *test, bool lanes)
{
	struct ppe_test_hw *hw;

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, ppe_test), 0);

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	test->priv = hw;
	hw->test = test;
	hw->soc = test->param_value ? *(const struct ppe_soc **)test->param_value :
				      &ppe_soc_ipq8074;
	__skb_queue_head_init(&hw->in);
	spin_lock_init(&hw->in.lock);
	INIT_LIST_HEAD(&hw->props);
	INIT_LIST_HEAD(&hw->ends);
	hw->root = of_find_node_by_path("/ppe-test");
	KUNIT_ASSERT_NOT_NULL(test, hw->root);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_dev_del,
							hw->root), 0);
	hw->dev = kunit_device_register(test, "ppe-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw->dev);

	ppe_test_clks_init(hw);
	ppe_test_rst_init(hw);
	ppe_test_irqs_init(hw);
	if (lanes)
		ppe_test_pcs_init(hw);
	ppe_test_mdio_init(hw);
	kunit_activate_static_stub(test, ppe_state_init, ppe_test_state_init);

	return hw;
}

int ppe_test_hw_init(struct kunit *test)
{
	ppe_test_hw_setup(test, true);

	return 0;
}

struct ppe_test_end {
	struct list_head list;
	void (*func)(void *data);
	void *data;
};

/**
 * ppe_test_at_end() - what has to end before the board goes, if the test does not get there
 * @hw: the board
 * @func: ends it. KUnit's own actions run when the board is gone.
 * @data: its argument
 */
void ppe_test_at_end(struct ppe_test_hw *hw, void (*func)(void *), void *data)
{
	struct ppe_test_end *end = kunit_kzalloc(hw->test, sizeof(*end), GFP_KERNEL);

	if (!end) {
		func(data);
		KUNIT_FAIL_AND_ABORT(hw->test, "no memory");
	}
	end->func = func;
	end->data = data;
	list_add(&end->list, &hw->ends);
}

/**
 * ppe_test_end_now() - end it
 * @hw: the board
 * @func: as for ppe_test_at_end()
 * @data: likewise
 */
void ppe_test_end_now(struct ppe_test_hw *hw, void (*func)(void *), void *data)
{
	struct ppe_test_end *end;

	list_for_each_entry(end, &hw->ends, list)
		if (end->func == func && end->data == data) {
			list_del(&end->list);
			func(data);
			return;
		}
	KUNIT_FAIL(hw->test, "ended already");
}

void ppe_test_hw_exit(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_end *end, *next;
	unsigned int i;

	if (!hw)
		return;

	/* A test sets the shaper without a qdisc, which would take it along with the port. */
	for (i = 0; hw->ppe && i < PPE_SHAPE_DIRS; i++)
		ppe_shape_clear(hw->ppe, i);
	list_for_each_entry_safe(end, next, &hw->ends, list) {
		list_del(&end->list);
		end->func(end->data);
	}
	ppe_test_hw_remove(hw);
	ppe_test_props_back(hw);
	skb_queue_purge(&hw->in);
}

/* Ports */

static rx_handler_result_t ppe_test_receive(struct sk_buff **pskb)
{
	struct ppe_test_hw *hw = rcu_dereference((*pskb)->dev->rx_handler_data);

	skb_queue_tail(&hw->in, *pskb);

	return RX_HANDLER_CONSUMED;
}

/* The host sends nothing by itself by a device that is about to be opened. */
void ppe_test_quiet(struct net_device *dev)
{
	struct inet6_dev *idev;

	ASSERT_RTNL();
	idev = __in6_dev_get(dev);
	if (idev)
		WRITE_ONCE(idev->cnf.disable_ipv6, 1);
}

/* Open a port. What it receives goes to @hw->in, and only the test sends. */
struct net_device *ppe_test_open(struct ppe_test_hw *hw, unsigned int port)
{
	struct net_device *dev = hw->ppe->ports[port];
	struct kunit *test = hw->test;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, dev);
	rtnl_lock();
	ppe_test_quiet(dev);
	ret = netdev_rx_handler_register(dev, ppe_test_receive, hw);
	if (!ret)
		ret = dev_open(dev, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);

	return dev;
}

void ppe_test_close(struct net_device *dev)
{
	rtnl_lock();
	dev_close(dev);
	netdev_rx_handler_unregister(dev);
	rtnl_unlock();
}

static bool ppe_test_lie_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_lie *lie = arg;

	if (reg != lie->reg || !in_task())
		return false;
	*val = lie->val;
	lie->num++;

	return true;
}

/**
 * ppe_test_lie() - have a register say something else
 * @m: the model
 * @lie: which one and what, or NULL for the truth again. Polls and interrupts get
 *	that all the time.
 */
void ppe_test_lie(struct ppe_model *m, struct ppe_test_lie *lie)
{
	WRITE_ONCE(m->peek, NULL);
	synchronize_net();
	m->peek_arg = lie;
	/* The model finds the argument when it finds the function. */
	smp_store_release(&m->peek, lie ? ppe_test_lie_peek : NULL);
}

struct ppe_test_pcs *ppe_test_pcs_of(struct ppe_test_hw *hw, unsigned int port)
{
	if (hw->port_pcs[port])
		return hw->port_pcs[port];

	return port < 5 ? &hw->pcs[0][port - 1] : &hw->pcs[port - 4][0];
}

bool ppe_test_mac_on(struct ppe_test_hw *hw, unsigned int port)
{
	const struct ppe_port *p = netdev_priv(hw->ppe->ports[port]);

	return p->xgmac ? *ppe_model_entry(hw->m, PPE_TBL_XGMAC_TX_CONF, port - 5) &
			  PPE_XGMAC_TX_EN :
			  *ppe_model_entry(hw->m, PPE_TBL_GMAC_ENABLE, port - 1) &
			  PPE_GMAC_TX_EN;
}

static unsigned int ppe_test_seed;
module_param(ppe_test_seed, uint, 0444);

/**
 * ppe_test_random() - begin the random numbers of a test
 * @rnd: their state
 * @seed: number of the test
 *
 * They are the same in each run. qcom_ppe_v1.ppe_test_seed=3 on the command line of the
 * kernel gives others.
 */
void ppe_test_random(struct rnd_state *rnd, u64 seed)
{
	prandom_seed_state(rnd, seed + ((u64)ppe_test_seed << 32));
}

/* The PCS of a port with in-band signalling sees a link. */
void ppe_test_link(struct ppe_test_hw *hw, unsigned int port, int speed,
		   int duplex, int pause)
{
	struct ppe_test_pcs *p = ppe_test_pcs_of(hw, port);
	struct net_device *dev = hw->ppe->ports[port];

	if (netif_carrier_ok(dev))
		ppe_test_no_link(hw, port);
	p->state.speed = speed;
	p->state.duplex = duplex;
	p->state.pause = pause;
	p->state.link = true;
	phylink_pcs_change(&p->pcs, true);
	KUNIT_ASSERT_TRUE_MSG(hw->test, ppe_test_wait(netif_carrier_ok(dev)),
			      "port %u has no link", port);
}

void ppe_test_no_link(struct ppe_test_hw *hw, unsigned int port)
{
	struct ppe_test_pcs *p = ppe_test_pcs_of(hw, port);
	struct net_device *dev = hw->ppe->ports[port];

	/* The carrier goes first, the MAC last. */
	p->state.link = false;
	phylink_pcs_change(&p->pcs, false);
	KUNIT_ASSERT_TRUE_MSG(hw->test, ppe_test_wait(!netif_carrier_ok(dev)),
			      "port %u keeps its link", port);
	KUNIT_ASSERT_TRUE_MSG(hw->test, ppe_test_wait(!ppe_test_mac_on(hw, port)),
			      "the MAC of port %u stays on", port);
}
