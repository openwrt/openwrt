/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_TEST_HW_H__
#define __PPE_TEST_HW_H__

#include <kunit/test.h>
#include <linux/clk-provider.h>
#include <linux/irq_work.h>
#include <linux/kprobes.h>
#include <linux/phylink.h>
#include <linux/prandom.h>
#include <linux/reset-controller.h>
#include <linux/skbuff.h>

#include "ppe_model.h"
#include "ppe_port.h"

struct irq_domain;
struct mii_bus;
struct platform_device;

#define PPE_TEST_CLKS		64
/* Clocks of each lane's registers, two per lane, and what one may pass on */
#define PPE_TEST_CLK_LANE	56
#define PPE_TEST_CLK_REF	62
/* Two resets per lane */
#define PPE_TEST_RST_LANE	8
#define PPE_TEST_PCS		3
#define PPE_TEST_PCS_CHANNELS	5
#define PPE_TEST_IRQS		64
#define PPE_TEST_IRQ_RX		32
#define PPE_TEST_IRQ_MISC	63

/* Where a generator takes its clock from: the crystal, its lane or the first */
enum {
	PPE_TEST_XO,
	PPE_TEST_LANE,
	PPE_TEST_LANE0,
};

struct ppe_test_gen;
struct ppe_test_hw;

/**
 * struct ppe_test_clk - a clock
 * @hw: clock framework's part
 * @board: the board it is on
 * @rate: of one that has no parent
 * @on: how often it is enabled
 * @open: the boot loader has left this gate open
 * @dead: it cannot be enabled
 * @stuck: it takes no other rate
 * @gen: rates of a generator
 * @from: source of a generator. That is what the hardware uses, the clock
 *	framework may think of another one.
 * @div: divider, of a generator in halves
 */
struct ppe_test_clk {
	struct clk_hw hw;
	struct ppe_test_hw *board;
	unsigned long rate;
	int on;
	bool open;
	bool dead;
	bool stuck;
	const struct ppe_test_gen *gen;
	u8 from;
	u8 div;
};

/* An interrupt. It is raised on the core it is meant for. */
struct ppe_test_irq {
	struct irq_work work;
	struct irq_domain *domain;
	unsigned int hwirq;
	int cpu;
};

struct ppe_test_pcs {
	struct phylink_pcs pcs;
	struct phylink_link_state state;
};

/**
 * struct ppe_test_hw - a board with the switch, all in memory
 * @test: the test it is for
 * @soc: the chip
 * @root: node of everything
 * @dev: device of the clocks, resets and so on
 * @pdev: the switch
 * @ppe: its driver's state
 * @m: its registers
 * @irqs: its interrupts
 * @irq: the same, one by one
 * @raised: how many there were so far
 * @rst: its resets
 * @asserted: resets that are held, a bit each
 * @lane_reset: called before one of a lane is asserted or released
 * @lanes: for that
 * @rst_fail: resets that cannot be asserted, a bit each
 * @rst_stay: resets that cannot be released
 * @clk: clocks: 0 to 5 the switch's and the DMA engine's, 6 the crystal, then
 *	eight per port: its MAC, and gate, divider and generator per direction
 * @clks: the same for consumers
 * @lanes_off: lanes that give no clock, a bit each
 * @stuck: gates that did not move because their clock stood still
 * @by_zero: dividers that were to give 0 Hz
 * @pcs_clk: receive and transmit clock of each lane that has a stand-in
 * @pcs: channels of these
 * @port_pcs: the channel of a port, NULL for the one it has on the board
 * @bus: MDIO bus with one PHY
 * @phy: registers of the PHY
 * @phy_mmd: address of an indirect access
 * @eee_adv: speeds with EEE the PHY offers
 * @phy_neg: the PHY negotiates again, and has no link when next asked
 * @phy_dead: the PHY is found, but does not say what it can do
 * @in: frames the driver received
 * @props: properties that were changed
 * @ends: what has to end before the board goes
 * @tbl: names of the tables
 * @taken: queues that are not free for the driver
 */
struct ppe_test_hw {
	struct kunit *test;
	const struct ppe_soc *soc;
	struct device_node *root;
	struct device *dev;
	struct platform_device *pdev;
	struct ppe *ppe;
	struct ppe_model *m;
	struct irq_domain *irqs;
	struct ppe_test_irq irq[PPE_TEST_IRQS];
	atomic_t raised;
	struct reset_controller_dev rst;
	unsigned long asserted;
	void (*lane_reset)(struct ppe_test_hw *hw, unsigned int id, bool on);
	void *lanes;
	unsigned long rst_fail;
	unsigned long rst_stay;
	struct ppe_test_clk clk[PPE_TEST_CLKS];
	struct clk_hw_onecell_data *clks;
	unsigned long lanes_off;
	unsigned int stuck;
	unsigned int by_zero;
	struct ppe_test_clk pcs_clk[PPE_TEST_PCS][2];
	struct ppe_test_pcs pcs[PPE_TEST_PCS][PPE_TEST_PCS_CHANNELS];
	struct ppe_test_pcs *port_pcs[PPE_PORTS];
	struct mii_bus *bus;
	u16 phy[32];
	u16 phy_mmd;
	u16 eee_adv;
	bool phy_neg;
	bool phy_dead;
	struct sk_buff_head in;
	struct list_head props;
	struct list_head ends;
	const char *tbl[PPE_TBL_COUNT];
	unsigned int taken;
};

/*
 * What can be made to fail. A sleep returns at once, for tests that would spend
 * their time in the waits after a reset.
 */
enum ppe_test_fault {
	PPE_TEST_SLAB,
	PPE_TEST_PAGE,
	PPE_TEST_MAP,
	PPE_TEST_SLEEP,
	PPE_TEST_SYNC,
};

/* Places in the code that were made to fail, all of them or the driver's own */
struct ppe_test_sites {
	bool driver;
	unsigned int num;
	u32 site[4096];
};

/**
 * struct ppe_test_fail - a function of the kernel that fails
 * @kp: the probe at its entry
 * @task: whose calls count, NULL for those of the softirqs
 * @on: the test has begun. Setting up the probe takes memory as well.
 * @left: calls that go well before
 * @num: calls that fail then
 * @flags: which argument has the allocation flags, or -1
 * @pages: it is the page allocator
 * @hits: calls that failed
 * @ret: what a failed call returns
 * @sites: the first call to fail is one from a place that is not in there
 * @under: function further up in the calls that fail, in any context
 * @at: where the first call that failed came from
 * @seen: looks at the calls, which go on as always
 */
struct ppe_test_fail {
	struct kprobe kp;
	struct task_struct *task;
	bool on;
	atomic_t left;
	unsigned int num;
	int flags;
	bool pages;
	atomic_t hits;
	unsigned long ret;
	struct ppe_test_sites *sites;
	const char *under;
	unsigned long at[16];
	void (*seen)(struct ppe_test_fail *f, struct pt_regs *regs);
};

/* A case that runs for each chip */
#define PPE_TEST_CASE(_name)						\
	KUNIT_CASE_PARAM_ATTR(_name, ppe_test_soc_params,		\
			      { .speed = KUNIT_SPEED_SLOW })

const void *ppe_test_soc_params(struct kunit *test, const void *prev,
				char *desc);
__printf(2, 3)
const char *ppe_test_name(struct kunit *test, const char *fmt, ...);
int ppe_test_gate_lane(const struct ppe_test_clk *gate);
bool ppe_test_gate_runs(const struct ppe_test_clk *gate);
struct ppe_test_hw *ppe_test_hw_setup(struct kunit *test, bool lanes);
int ppe_test_hw_init(struct kunit *test);
void ppe_test_hw_exit(struct kunit *test);
void ppe_test_at_end(struct ppe_test_hw *hw, void (*func)(void *), void *data);
void ppe_test_end_now(struct ppe_test_hw *hw, void (*func)(void *), void *data);
int ppe_test_hw_probe(struct ppe_test_hw *hw);
void ppe_test_hw_remove(struct ppe_test_hw *hw);
void ppe_test_hw_unbind(struct ppe_test_hw *hw);
int ppe_test_hw_bind(struct ppe_test_hw *hw);
struct device_node *ppe_test_hw_node(struct ppe_test_hw *hw);
struct device_node *ppe_test_node(struct ppe_test_hw *hw, const char *path);
void ppe_test_prop(struct kunit *test, struct device_node *np, const char *name,
		   const void *value, int len);
void ppe_test_props_back(struct ppe_test_hw *hw);
/* The driver holds the engine in reset while its memory goes, and resets it again before use. */
#define PPE_TEST_RESTART	2

void ppe_test_hw_sync(struct ppe_test_hw *hw);

/* A guest that stood still for longer than this has not shown what a law does with time, in us */
#define PPE_TEST_STOOD	20000

void ppe_test_beats_start(struct kunit *test);
unsigned int ppe_test_stood(void);

u64 ppe_test_rate_of(const struct ppe *ppe, unsigned int slot, u32 rate,
		     unsigned int unit);

/* The class of each DSCP */
extern const u8 ppe_test_diffserv4[64];
extern const u8 ppe_test_diffserv3[64];
u8 ppe_test_dscp_prio(u8 dscp);

void ppe_test_quiet(struct net_device *dev);
struct net_device *ppe_test_open(struct ppe_test_hw *hw, unsigned int port);
void ppe_test_close(struct net_device *dev);

/**
 * struct ppe_test_lie - a register that says something else to a task
 * @reg: the register
 * @val: what it says
 * @num: how often it was asked
 */
struct ppe_test_lie {
	u32 reg;
	u32 val;
	unsigned int num;
};

void ppe_test_lie(struct ppe_model *m, struct ppe_test_lie *lie);
void ppe_test_random(struct rnd_state *rnd, u64 seed);
struct ppe_test_pcs *ppe_test_pcs_of(struct ppe_test_hw *hw, unsigned int port);
void ppe_test_link(struct ppe_test_hw *hw, unsigned int port, int speed,
		   int duplex, int pause);
void ppe_test_no_link(struct ppe_test_hw *hw, unsigned int port);
bool ppe_test_mac_on(struct ppe_test_hw *hw, unsigned int port);

#if IS_BUILTIN(CONFIG_QCOM_PPE_V1) && defined(CONFIG_FUNCTION_ERROR_INJECTION)
extern struct kmem_cache *radix_tree_node_cachep;

void ppe_test_fail_start(struct kunit *test, struct ppe_test_fail *f,
			 enum ppe_test_fault what, bool softirq,
			 unsigned int after, unsigned int num);
void ppe_test_fail_next(struct kunit *test, struct ppe_test_fail *f,
			enum ppe_test_fault what, struct ppe_test_sites *sites,
			bool softirq, unsigned int after, unsigned int num);
void ppe_test_watch(struct kunit *test, struct ppe_test_fail *f,
		    enum ppe_test_fault what,
		    void (*seen)(struct ppe_test_fail *f, struct pt_regs *regs));
void ppe_test_fail_under(struct kunit *test, struct ppe_test_fail *f,
			 enum ppe_test_fault what, const char *name);
void *ppe_test_fail_place(const struct ppe_test_fail *f);
unsigned int ppe_test_fail_stop(struct ppe_test_fail *f);
#else
static inline void ppe_test_fail_start(struct kunit *test, struct ppe_test_fail *f,
				       enum ppe_test_fault what, bool softirq,
				       unsigned int after, unsigned int num)
{
	kunit_skip(test, "needs CONFIG_FUNCTION_ERROR_INJECTION");
}

static inline void ppe_test_fail_next(struct kunit *test, struct ppe_test_fail *f,
				      enum ppe_test_fault what, struct ppe_test_sites *sites,
				      bool softirq, unsigned int after, unsigned int num)
{
	kunit_skip(test, "needs CONFIG_FUNCTION_ERROR_INJECTION");
}

static inline void ppe_test_watch(struct kunit *test, struct ppe_test_fail *f,
				  enum ppe_test_fault what,
				  void (*seen)(struct ppe_test_fail *f, struct pt_regs *regs))
{
	kunit_skip(test, "needs CONFIG_FUNCTION_ERROR_INJECTION");
}

static inline void ppe_test_fail_under(struct kunit *test, struct ppe_test_fail *f,
				       enum ppe_test_fault what, const char *name)
{
	kunit_skip(test, "needs CONFIG_FUNCTION_ERROR_INJECTION");
}

static inline void *ppe_test_fail_place(const struct ppe_test_fail *f)
{
	return NULL;
}

static inline unsigned int ppe_test_fail_stop(struct ppe_test_fail *f)
{
	return atomic_read(&f->hits);
}
#endif

/*
 * Wait for up to two seconds until something is so. A guest that did not run for that
 * long has not looked: so it does not give up before it has done that often, too.
 */
#define ppe_test_wait(_cond) ({						\
	unsigned long __end = jiffies + 2 * HZ;				\
	unsigned int __looks = 0;					\
	bool __ok;							\
									\
	while (!(__ok = !!(_cond)) &&					\
	       (__looks++ < 10000 || time_before(jiffies, __end)))	\
		usleep_range(50, 100);					\
	__ok;								\
})

#endif
