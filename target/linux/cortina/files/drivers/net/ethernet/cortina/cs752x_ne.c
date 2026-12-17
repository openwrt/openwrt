// SPDX-License-Identifier: GPL-2.0
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mfd/syscon.h>
#include <linux/rcupdate.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/of_reserved_mem.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/suspend.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/rtnetlink.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/tcp.h>

#include "cs752x_ne.h"
#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
#include <linux/cs7542_ft_live.h>
#endif

#ifdef CONFIG_CS7542_FE_LIVE_OWNER
#include <linux/cs7542_fe_live.h>
#include <linux/cs7542_wfo_native.h>
#include "cs_wfo_transport.h"
#include "cs_fe_retire.h"
#endif

#define CS_NE_PORTS			3
#define CS_NE_RX_INSTANCES		9
#define CS_NE_TX_INSTANCES		2
#define CS_NE_VOQS			112
#define CS_NE_CPU_VOQ_BASE		48
#define CS_NE_MAX_PKT_LEN		9040
#define CS_NE_MIN_PKT_LEN		64
#define CS_NE_MAX_CPU_BUFFERS		4096
#define CS_NE_BUF_DATA_MAX		3584
#define CS_NE_BUF_HDR_OFF		0x100
#define CS_NE_BUF_DATA_END		(CS_NE_BUF_HDR_OFF + CS_NE_BUF_DATA_MAX)
#define CS_NE_TX_DESC_ORDER		10
#define CS_NE_TX_DESC_NUM		BIT(CS_NE_TX_DESC_ORDER)
#define CS_NE_TX_MAX_FRAGS		16
/* Each running port can already have one xmit in flight. */
#define CS_NE_TX_WAKE_THRESH		(CS_NE_PORTS * (CS_NE_TX_MAX_FRAGS + 1) + 1)
#define CS_NE_TX_TIMER_US		200
#define CS_NE_TX_STOP_TIMER_US		100000
#define CS_NE_TX_REAP_THRESH		(CS_NE_TX_DESC_NUM / 4)
#define CS_NE_ACCESS_TIMEOUT_US		10000
#define CS_NE_DRAIN_TIMEOUT_US		100000
#define CS_NE_LSO_TX_QUEUES		8
#define CS_NE_RX_SETTLE_US		16
/* Bound immediate NAPI repolls before waiting for a DMA-owned head. */
#define CS_NE_RX_OWN_POLLS		4
#define CS_NE_HDRA_CPU_PKT		0xc30001

#define GLOBAL_NETWORK_ENGINE_INTENABLE_0	0x074

#define NI_INTF_RST_CONFIG		0x000
#define   NI_INTF_RST_GE_ALL		GENMASK(2, 0)
#define NI_ETH_INT_CONFIG1		0x004
#define   NI_INT_CFG_GE_MASK(p)		(GENMASK(2, 0) << ((p) * 8))
#define   NI_INT_CFG_GE(p, v)		((v) << ((p) * 8))
#define   NI_INT_CFG_RGMII_1000		2
#define   NI_INT_CFG_RGMII_100		3
#define   NI_PHY_MODE_GE(p)		BIT(4 + (p) * 8)
#define   NI_RMII_CLKSRC_GE(p)		BIT(5 + (p) * 8)
#define   NI_TX_USE_GEFIFO_GE(p)	BIT(6 + (p) * 8)
#define   NI_INV_CLK_OUT_GE(p)		BIT(7 + (p) * 8)
#define NI_ETH_INT_CONFIG2		0x008
#define   NI_INT_CONFIG2_GE_MASK(p)	(0xff << ((p) * 8))
#define   NI_TX_INTF_LP_TIME_GE(p)	BIT(5 + (p) * 8)
#define NI_ETH_MGMT_PT_CONFIG		0x00c
#define NI_ETH_MAC_CONFIG0(p)		(0x010 + (p) * 12)
#define   NI_MAC_SPEED_10		BIT(0)
#define   NI_MAC_HALF_DUPLEX		BIT(1)
#define   NI_MAC_RX_EN			BIT(2)
#define   NI_MAC_TX_EN			BIT(3)
#define   NI_MAC_RX_FLOW_DISABLE	BIT(8)
#define   NI_MAC_TX_FLOW_DISABLE	BIT(12)
#define   NI_MAC_RX_RST			BIT(30)
#define   NI_MAC_TX_RST			BIT(31)
#define   NI_MAC_CONFIG0_INIT		0xc0100800
#define NI_PKT_LEN_CONFIG		0x050
#define   NI_MAX_PKT_SIZE		GENMASK(13, 0)
#define   NI_MIN_PKT_SIZE		GENMASK(25, 16)
#define NI_RX_CNTRL_CONFIG0(i)		(0x058 + (i) * 8)
#define   NI_RUNT_DROP_DIS		BIT(6)
#define NI_RX_CNTRL_CONFIG1(i)		(0x05c + (i) * 8)
#define NI_RX_AGG_CONFIG		0x098
#define   NI_RX_PORT_CAL_DIS		BIT(0)
#define   NI_RX_FIFO_DIS		BIT(1)
#define   NI_RX_FIFO_SRST		BIT(8)
#define NI_RX_PORT_CAL_ACCESS		0x0ac
#define NI_RX_PORT_CAL_DATA		0x0b0
#define NI_SCH_BP_THLD_ETH		0x0c0
#define   NI_SCH_BP_THLD_ETH_ASIC	0x082a00f8
#define NI_MISC_CONFIG			0x0c8
#define   NI_MC_ACCEPT_ALL		BIT(14)
#define   NI_RXMIB_MODE			BIT(16)
#define   NI_TXMIB_MODE			BIT(17)
#define NI_TX_VOQ_LKUP_ACCESS		0x0cc
#define NI_TX_VOQ_LKUP_DATA1		0x0d0
#define NI_TX_VOQ_LKUP_DATA0		0x0d4
#define   NI_TXEM_DISCRC		BIT(4)
#define NI_CPUXRAM_ADRCFG_RX(i)		(0x1ac + (i) * 4)
#define NI_CPUXRAM_ADRCFG_TX(i)		(0x1d0 + (i) * 4)
#define NI_CPUXRAM_CFG			0x1d8
#define   NI_CPUXRAM_PKT_DIS_MASK	GENMASK(10, 0)
#define   NI_CPUXRAM_RX_PKT_DIS		GENMASK(8, 0)
#define   NI_CPUXRAM_TX0_PKT_DIS	BIT(9)
#define NI_CPUXRAM_SCH_BP_CFG(i)	(0x1e4 + (i) * 4)
#define   NI_XRAM_SCH_RDY_MODE		BIT(15)
#define   NI_XRAM_SCH_RDY_FREE_THLD	30
#define NI_CPUXRAM_CPU_CFG_RX(i)	(0x204 + (i) * 24)
#define NI_CPUXRAM_CPU_STA_RX(i)	(0x208 + (i) * 24)
#define NI_CPUXRAM_INT_COLSC_CFG(i)	(0x20c + (i) * 24)
#define NI_CPUXRAM_RXPKT_INTERRUPT(i)	(0x3a0 + (i) * 8)
#define NI_CPUXRAM_RXPKT_INTENABLE(i)	(0x3a4 + (i) * 8)
#define   NI_XRAM_PTR_MASK		GENMASK(10, 0)

#define NE_ACCESS			BIT(31)
#define NE_ACCESS_WRITE			BIT(30)

#define QM_CONFIG_0			0x000
#define   QM_INIT			BIT(0)
#define   QM_EGRESS_FC_INT_THRESHOLD	GENMASK(5, 4)
#define   QM_MTU			GENMASK(15, 8)
#define   QM_MAX_PKT_LEN		GENMASK(29, 16)
#define   QM_CPU_FULL_ACCESS		BIT(31)
#define QM_CONFIG_1			0x004
#define   QM_MEM_CONFIG			GENMASK(1, 0)
#define   QM_CPU_BANKS			GENMASK(6, 4)
#define   QM_PAGING_SIZE		BIT(9)
#define QM_CONFIG_1_LINUX		(FIELD_PREP(QM_MEM_CONFIG, 2) | \
					 FIELD_PREP(QM_CPU_BANKS, 7) | \
					 QM_PAGING_SIZE)
#define QM_STATUS_0			0x014
#define   QM_INIT_DONE			BIT(0)
#define QM_FLUSH_STATUS			0x01c
#define   QM_FLUSH_ACTIVE		BIT(0)
#define   QM_FLUSH_FIFO_CNT		GENMASK(7, 4)
#define QM_CPU_PATH_CONFIG_0		0x038
#define   QM_CPU_BUFFERS		GENMASK(12, 0)
#define   QM_MAX_CPU_PKT_LEN		GENMASK(29, 16)
#define QM_CPU_PATH_CONFIG_1		0x03c
#define   QM_LINUX_MODE			BIT(0)
#define QM_CPU_PATH_VOQ_MAP(i)		(0x040 + (i) * 4)
#define QM_CPU_PATH_LINUX_SDRAM_ADDR(i)	(0x060 + (i) * 4)
#define QM_CPU_PATH_STATUS_0		0x080
#define   QM_SDRAM_ADDR_FIFO_WR_CNT	GENMASK(4, 0)
#define QM_QUE_PROFILE_MEM_ACCESS	0x1c0
#define QM_QUE_PROFILE_MEM_DATA		0x1c4
#define   QM_PROFILE_PACKET_PORT	BIT(1)
#define   QM_PROFILE_DS_SPEED		GENMASK(10, 2)
#define   QM_PROFILE_PRIORITY		GENMASK(13, 11)
#define QM_SPARE			0x1f8

#define DMA_LSO_RXDMA_CONTROL		0x000
#define DMA_LSO_TXDMA_CONTROL		0x004
#define   DMA_ENABLE			BIT(0)
#define   DMA_BURST_LEN			GENMASK(3, 2)
#define DMA_LSO_TXQ_CONTROL(q)		(0x008 + (q) * 4)
#define DMA_LSO_TXQ_BASE_DEPTH(q)	(0x0c8 + (q) * 4)
#define DMA_LSO_TXQ_WPTR(q)		(0x0e8 + (q) * 8)
#define DMA_LSO_TXQ_RPTR(q)		(0x0ec + (q) * 8)
#define   DMA_PTR_MASK			GENMASK(12, 0)
#define DMA_LSO_INTERRUPT_0		0x1d0
#define DMA_LSO_INTENABLE_0		0x1d4
#define DMA_LSO_TXQ_INTERRUPT(q)	(0x228 + (q) * 8)
#define DMA_LSO_TXQ_INTENABLE(q)	(0x22c + (q) * 8)
#define DMA_AXI_CONFIG			0x300
#define   DMA_AXI_WRITE_ARB_CH0_2	GENMASK(15, 13)
#define   DMA_AXI_READ_ARB_CH0_2	GENMASK(23, 21)
#define   DMA_AXI_WRITE_OUTTRANS	GENMASK(25, 24)
#define DMA_AXI_READ_DRR_0_3		0x30c
#define DMA_AXI_READ_DRR_4_7		0x310
#define DMA_AXI_WRITE_DRR_0_3		0x314
#define DMA_AXI_WRITE_DRR_4_7		0x318
#define DMA_AXI_READ_TIMEOUT		0x320
#define DMA_AXI_WRITE_TIMEOUT		0x324

#define TX_DESC_OWN			BIT(31)
#define TX_DESC_SOF			BIT(28)
#define TX_DESC_EOF			BIT(27)
#define TX_DESC_LEN			GENMASK(15, 0)
#define TX_LSO_SEGMENT_EN		BIT(16)
#define TX_LSO_IP_LENFIX_EN		BIT(22)
#define TX_HDRA_DVOQ			GENMASK(10, 3)

#define XR_NEXT_LINK			GENMASK(11, 0)
#define XR_ERROR			BIT(29)
#define XR_OWNERSHIP			BIT(31)
#define HDRE_PKT_SIZE			GENMASK(13, 0)
#define HDRE_BUF_COUNT			GENMASK(31, 29)
#define HDRE_CPU_HEADER_HI		BIT(4)
#define XRAM_BUF_MASK			0xfffff000
#define CS_NE_RX_DMA_SHIFT		12
#define CS_NE_RX_BUF_SIZE		SZ_4K
#define CS_NE_RX_MAX_BUFS		4
#define CS_NE_RX_PUBLISH_BATCH		8
#define CS_NE_RX_REFILL_BUDGET		64
#define CS_NE_RX_BUF_ADDR		40
#define CS_NE_RX_LINEAR_HEAD		256

static const u16 cs_ne_xram_rx_units[CS_NE_RX_INSTANCES] = {
	525, 525, 525, 7, 7, 7, 91, 91, 56
};

static const u16 cs_ne_xram_tx_units[CS_NE_TX_INSTANCES] = { 214, 0 };
static const u16 cs_ne_rx_pool_size[CS_NE_PORTS] = { 1024, 1024, 256 };

struct cs_ne;

enum cs_ne_rx_state {
	CS_NE_RX_PENDING,
	CS_NE_RX_HW,
	CS_NE_RX_CPU,
};

struct cs_ne_rx_buf {
	struct page *page;
	void *cpu;
	dma_addr_t dma;
	struct list_head pending;
	enum cs_ne_rx_state state;
	u8 pool;
};

struct cs_ne_tx_buf {
	struct sk_buff *skb;
	dma_addr_t dma;
	u16 len;
	u16 packet_len;
	u8 port;
	bool page;
};

struct cs_ne_txq {
	struct work_struct orphan_work;
	__le32 *desc;
	dma_addr_t desc_dma;
	struct cs_ne_tx_buf bufs[CS_NE_TX_DESC_NUM];
	u16 head;
	u16 tail;
	/* Serializes shared TX ring ownership and all port queue state. */
	spinlock_t lock;
	struct hrtimer timer;
	struct cs_ne *ne;
	/* Stop TX admission and queue wakeups together. */
	bool stopping;
	/* Only terminal cleanup stops completion polling. */
	bool poll_stopping;
	unsigned long last_progress;
	bool stalled;
	bool slow_poll;
	bool fault;
};

struct cs_ne_port {
#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
	struct cs7542_ft_live *live;
#endif

	struct cs_ne *ne;
	struct net_device *ndev;
	struct device_node *np;
	struct napi_struct napi;
	struct phylink *phylink;
	struct phylink_config phylink_config;
	phy_interface_t interface;
	int id;
	int irq;
	/* Serialize the RX interrupt latch and mask across IRQ and poll. */
	spinlock_t rx_irq_lock;
	u32 rx_poll_seq;
	u32 rd;
	u16 rx_first;
	u16 rx_end;
	u16 discard_units;
	u8 rx_owned_polls;
	bool rx_fault;
	struct hrtimer rx_retry;
	ktime_t rx_tail_due;
	u32 rx_retry_seq;
	/*
	 * Published under txq.lock after IRQ/NAPI setup; gates shared wakeups.
	 * netif_running() is already true while ndo_open() can still fail.
	 */
	bool opened;
	/* Frames still owned by the shared TX ring, updated under txq.lock. */
	u32 tx_pending;
	bool registered;
};

enum cs_ne_reset {
	CS_NE_RST_NI,
	CS_NE_RST_FE,
	CS_NE_RST_TM,
	CS_NE_RST_SCH,
	CS_NE_RST_QM,
	CS_NE_RST_DMA,
	CS_NE_RST_XRAM,
	CS_NE_NUM_RESETS,
};

static const char * const cs_ne_reset_names[CS_NE_NUM_RESETS] = {
	[CS_NE_RST_NI] = "ni",
	[CS_NE_RST_FE] = "fe",
	[CS_NE_RST_TM] = "tm",
	[CS_NE_RST_SCH] = "sch",
	[CS_NE_RST_QM] = "qm",
	[CS_NE_RST_DMA] = "dma",
	[CS_NE_RST_XRAM] = "xram",
};

struct cs_ne_rx_pool {
	/* Protects buffer ownership during NAPI claims and QM handoff. */
	spinlock_t lock;
} ____cacheline_aligned_in_smp;

struct cs_ne {
	struct list_head pinned_node;
	struct notifier_block pinned_pm;
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	struct cs7542_fe_live *fe_live;
#endif
	struct device *dev;
	/*
	 * Protect shared MAC fields and the admission gate. Its hard
	 * timer restores the gate even on PREEMPT_RT.
	 */
	raw_spinlock_t ni_lock;
	struct regmap *global;
	struct reset_control_bulk_data resets[CS_NE_NUM_RESETS];
	void __iomem *ni;
	void __iomem *dma;
	void __iomem *fe;
	void __iomem *qm;
	void __iomem *tm;
	void __iomem *sch;
	void __iomem *xram;
	struct cs_ne_port *ports[CS_NE_PORTS];
	u8 addresses[CS_NE_PORTS][ETH_ALEN];
	unsigned int random_addresses;
	struct cs_ne_txq txq;
	/* Nested inside rx_lock only when handing a buffer to the QM. */
	struct cs_ne_rx_pool rx_pool[CS_NE_PORTS];
	/* Serializes pending lists, FIFO writes and refill work. */
	spinlock_t rx_lock;
	struct list_head rx_pending[CS_NE_PORTS];
	unsigned long rx_pending_pools;
	unsigned int rx_next_pool;
	struct delayed_work rx_retry;
	bool rx_stopping;
	bool hw_active;
	bool dma_quiesced;
	bool dma_pinned;
	bool hw_cleanup_done;
	/* RX mappings stay registered until hardware has been quiesced. */
	struct xarray rx_buffers ____cacheline_aligned_in_smp;
};

static u32 ni_rd(struct cs_ne *ne, u32 off)
{
	return readl(ne->ni + off);
}

static void ni_wr(struct cs_ne *ne, u32 off, u32 val)
{
	writel(val, ne->ni + off);
}

static void ni_rmw(struct cs_ne *ne, u32 off, u32 mask, u32 val)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&ne->ni_lock, flags);
	writel((readl(ne->ni + off) & ~mask) | (val & mask), ne->ni + off);
	raw_spin_unlock_irqrestore(&ne->ni_lock, flags);
}

static u32 qm_rd(struct cs_ne *ne, u32 off)
{
	return readl(ne->qm + off);
}

static void qm_wr(struct cs_ne *ne, u32 off, u32 val)
{
	writel(val, ne->qm + off);
}

static int cs_ne_wait_access(void __iomem *reg)
{
	u32 val;

	return readl_poll_timeout_atomic(reg, val, !(val & NE_ACCESS), 1,
					 CS_NE_ACCESS_TIMEOUT_US);
}

static int cs_ne_set_port_calendar(struct cs_ne *ne, u16 slot, u8 pspid)
{
	ni_wr(ne, NI_RX_PORT_CAL_DATA, pspid & 0x7);
	ni_wr(ne, NI_RX_PORT_CAL_ACCESS,
	      NE_ACCESS | NE_ACCESS_WRITE | (slot & 0x7f));
	return cs_ne_wait_access(ne->ni + NI_RX_PORT_CAL_ACCESS);
}

static int cs_ne_set_voq_map(struct cs_ne *ne, u8 voq, u8 did)
{
	ni_wr(ne, NI_TX_VOQ_LKUP_DATA0, (did & 0xf) | NI_TXEM_DISCRC);
	ni_wr(ne, NI_TX_VOQ_LKUP_DATA1, 0);
	ni_wr(ne, NI_TX_VOQ_LKUP_ACCESS,
	      NE_ACCESS | NE_ACCESS_WRITE | (voq & 0x7f));
	return cs_ne_wait_access(ne->ni + NI_TX_VOQ_LKUP_ACCESS);
}

static int cs_ne_voq_map_init(struct cs_ne *ne)
{
	int voq, did, ret;

	for (voq = 0; voq < CS_NE_VOQS; voq++) {
		if (voq < 24)
			did = voq / 8;
		else if (voq < 32)
			did = 4;
		else if (voq < 40)
			did = 5;
		else if (voq < 48)
			did = 6;
		else if (voq < 88)
			did = 8 + (voq - 48) / 8;
		else
			did = 8 + (voq - 88) / 8;
		ret = cs_ne_set_voq_map(ne, voq, did);
		if (ret)
			return dev_err_probe(ne->dev, ret,
					     "VOQ map %d timeout\n", voq);
	}
	return 0;
}

static int cs_ne_port_calendar_init(struct cs_ne *ne, unsigned int ports)
{
	int ret, i, j;

	for (i = 0; i < 12; i++) {
		for (j = 0; j < 8; j++) {
			ret = cs_ne_set_port_calendar(ne, i * 8 + j, j);
			if (ret)
				return dev_err_probe(ne->dev, ret,
						     "port calendar timeout\n");
		}
	}
	/* Keep GE2 slots whenever the board enables that MAC. */
	if (ports & BIT(2))
		return 0;

	for (i = 0; i < 12; i++) {
		ret = cs_ne_set_port_calendar(ne, i * 8 + 2, 4);
		if (ret)
			return dev_err_probe(ne->dev, ret,
					     "calendar override timeout\n");
	}
	return 0;
}

static void cs_ne_xram_init(struct cs_ne *ne)
{
	u32 reload = NI_CPUXRAM_RX_PKT_DIS | NI_CPUXRAM_TX0_PKT_DIS;
	u32 next = 0, val;
	int i;

	for (i = 0; i < CS_NE_RX_INSTANCES; i++)
		ni_wr(ne, NI_CPUXRAM_ADRCFG_RX(i), 0);
	for (i = 0; i < CS_NE_TX_INSTANCES; i++)
		ni_wr(ne, NI_CPUXRAM_ADRCFG_TX(i), 0);

	for (i = 0; i < CS_NE_RX_INSTANCES; i++) {
		val = 0;
		if (cs_ne_xram_rx_units[i]) {
			val = next + cs_ne_xram_rx_units[i] - 1;
			val = next | (val << 16);
			next += cs_ne_xram_rx_units[i];
		}
		ni_wr(ne, NI_CPUXRAM_ADRCFG_RX(i), val);
	}
	for (i = 0; i < CS_NE_TX_INSTANCES; i++) {
		val = 0;
		if (cs_ne_xram_tx_units[i]) {
			val = next + cs_ne_xram_tx_units[i] - 1;
			val = next | (val << 16);
			next += cs_ne_xram_tx_units[i];
		}
		ni_wr(ne, NI_CPUXRAM_ADRCFG_TX(i), val);
	}

	ni_rmw(ne, NI_CPUXRAM_CFG, NI_CPUXRAM_PKT_DIS_MASK, 0);
	/* Pulse packet-disable for the RX queues and TX0 to reload pointers. */
	ni_rmw(ne, NI_CPUXRAM_CFG, reload, reload);
	ni_rmw(ne, NI_CPUXRAM_CFG, reload, 0);
}

static int cs_ne_validate_qm(struct device *dev, struct device_node *np)
{
	struct reserved_mem *rmem;

	rmem = of_reserved_mem_lookup(np);
	if (!rmem || !of_property_read_bool(np, "no-map"))
		return dev_err_probe(dev, -EINVAL,
				     "QM requires unmapped memory\n");

	if (of_device_is_compatible(np, "shared-dma-pool") ||
	    of_property_present(np, "reusable"))
		return dev_err_probe(dev, -EINVAL,
				     "QM requires dedicated memory\n");

	/* Only the 512 MiB DDR layout is currently verified on CS7542. */
	if (rmem->base != 0x1c000000 || rmem->size != SZ_64M)
		return dev_err_probe(dev, -EINVAL,
				     "unsupported QM DDR reservation\n");

	return 0;
}

static int cs_ne_check_reserved_memory(struct cs_ne *ne)
{
	struct device *dev = ne->dev;
	struct device_node *np;
	int ret;

	np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!np)
		return dev_err_probe(dev, -EINVAL,
				     "QM reserved memory is required\n");

	ret = cs_ne_validate_qm(dev, np);
	of_node_put(np);

	return ret;
}

static int cs_ne_qm_init_cfg(struct cs_ne *ne)
{
	u32 val;

	/* CS7542 does not use the legacy MTU field. Retain its reset value. */
	val = (qm_rd(ne, QM_CONFIG_0) & QM_MTU) |
	      FIELD_PREP(QM_MAX_PKT_LEN, CS_NE_MAX_PKT_LEN) |
	      FIELD_PREP(QM_EGRESS_FC_INT_THRESHOLD, 1);
	qm_wr(ne, QM_CONFIG_0, val);

	val = qm_rd(ne, QM_CONFIG_1);
	val &= ~(QM_MEM_CONFIG | QM_CPU_BANKS | QM_PAGING_SIZE);
	val |= QM_CONFIG_1_LINUX;
	qm_wr(ne, QM_CONFIG_1, val);
	qm_wr(ne, QM_SPARE, 0);
	return 0;
}

static void cs_ne_qm_cpu_path_init(struct cs_ne *ne)
{
	int i;

	qm_wr(ne, QM_CPU_PATH_CONFIG_0,
	      FIELD_PREP(QM_CPU_BUFFERS, CS_NE_MAX_CPU_BUFFERS) |
	      FIELD_PREP(QM_MAX_CPU_PKT_LEN, CS_NE_MAX_PKT_LEN + 16));
	qm_wr(ne, QM_CPU_PATH_CONFIG_1, QM_LINUX_MODE);
	/* Groups 5..7 reuse the normal GMAC pools. */
	for (i = 0; i < 8; i++) {
		u32 pool = i < 5 ? i : i - 5;

		qm_wr(ne, QM_CPU_PATH_VOQ_MAP(i), pool * 0x249249);
	}
}

static int cs_ne_qm_set_profile(struct cs_ne *ne, int idx, u32 data)
{
	int ret;

	qm_wr(ne, QM_CONFIG_0, qm_rd(ne, QM_CONFIG_0) | QM_CPU_FULL_ACCESS);
	qm_wr(ne, QM_QUE_PROFILE_MEM_DATA, data);
	qm_wr(ne, QM_QUE_PROFILE_MEM_ACCESS,
	      NE_ACCESS | NE_ACCESS_WRITE | (idx & 0x7f));
	ret = cs_ne_wait_access(ne->qm + QM_QUE_PROFILE_MEM_ACCESS);
	qm_wr(ne, QM_CONFIG_0, qm_rd(ne, QM_CONFIG_0) & ~QM_CPU_FULL_ACCESS);
	return ret;
}

static int cs_ne_qm_init(struct cs_ne *ne)
{
	u32 val, data;
	int ret, i;

	qm_wr(ne, QM_CONFIG_0, qm_rd(ne, QM_CONFIG_0) | QM_INIT);
	ret = readl_poll_timeout(ne->qm + QM_STATUS_0, val, val & QM_INIT_DONE,
				 10, 100000);
	qm_wr(ne, QM_CONFIG_0, qm_rd(ne, QM_CONFIG_0) & ~QM_INIT);
	if (ret) {
		dev_err(ne->dev, "QM init timeout, status 0x%08x\n", val);
		return ret;
	}

	for (i = 0; i < CS_NE_VOQS; i++) {
		data = FIELD_PREP(QM_PROFILE_DS_SPEED, 500);
		if (i < 24)
			data |= QM_PROFILE_PACKET_PORT |
				FIELD_PREP(QM_PROFILE_PRIORITY, 3);
		else if (i < 40)
			data |= FIELD_PREP(QM_PROFILE_PRIORITY, 1);
		else if (i < 48)
			data |= FIELD_PREP(QM_PROFILE_PRIORITY, 4);
		ret = cs_ne_qm_set_profile(ne, i, data);
		if (ret) {
			dev_err(ne->dev, "QM profile %d timeout\n", i);
			return ret;
		}
	}
	return 0;
}

static int cs_ne_dma_init(struct cs_ne *ne)
{
	struct cs_ne_txq *txq = &ne->txq;
	u32 val;

	txq->desc = dma_alloc_coherent(ne->dev, CS_NE_TX_DESC_NUM * 32,
				       &txq->desc_dma, GFP_KERNEL);
	if (!txq->desc)
		return -ENOMEM;

	writel(FIELD_PREP(DMA_BURST_LEN, 3), ne->dma + DMA_LSO_RXDMA_CONTROL);
	writel(FIELD_PREP(DMA_BURST_LEN, 3), ne->dma + DMA_LSO_TXDMA_CONTROL);
	writel(0, ne->dma + DMA_LSO_TXQ_CONTROL(0));
	writel((txq->desc_dma & ~0xf) | CS_NE_TX_DESC_ORDER,
	       ne->dma + DMA_LSO_TXQ_BASE_DEPTH(0));
	val = readl(ne->dma + DMA_LSO_TXQ_RPTR(0)) & DMA_PTR_MASK;
	if (val >= CS_NE_TX_DESC_NUM)
		return dev_err_probe(ne->dev, -EIO,
				     "invalid initial TX pointer %#x\n", val);
	txq->head = val;
	txq->tail = txq->head;
	writel(txq->head, ne->dma + DMA_LSO_TXQ_WPTR(0));

	writel(0xfffc0000, ne->dma + DMA_AXI_READ_TIMEOUT);
	writel(0xfffc0000, ne->dma + DMA_AXI_WRITE_TIMEOUT);
	val = readl(ne->dma + DMA_AXI_CONFIG);
	val |= DMA_AXI_WRITE_ARB_CH0_2 | DMA_AXI_READ_ARB_CH0_2 |
	       DMA_AXI_WRITE_OUTTRANS;
	writel(val, ne->dma + DMA_AXI_CONFIG);
	writel(0xffffffff, ne->dma + DMA_AXI_READ_DRR_0_3);
	writel(0x0000ffff, ne->dma + DMA_AXI_READ_DRR_4_7);
	writel(0xffffffff, ne->dma + DMA_AXI_WRITE_DRR_0_3);
	writel(0x0000ffff, ne->dma + DMA_AXI_WRITE_DRR_4_7);
	writel(0, ne->dma + DMA_LSO_INTENABLE_0);
	writel(0, ne->dma + DMA_LSO_TXQ_INTENABLE(0));
	return 0;
}

static int cs_ne_ni_init(struct cs_ne *ne, unsigned int ports)
{
	int ret, i;
	u32 val;

	val = ni_rd(ne, NI_INTF_RST_CONFIG);
	ni_wr(ne, NI_INTF_RST_CONFIG, val | NI_INTF_RST_GE_ALL);
	ni_wr(ne, NI_INTF_RST_CONFIG, val & ~NI_INTF_RST_GE_ALL);

	ni_wr(ne, NI_SCH_BP_THLD_ETH, NI_SCH_BP_THLD_ETH_ASIC);
	for (i = 0; i < CS_NE_PORTS; i++)
		ni_wr(ne, NI_ETH_MAC_CONFIG0(i), NI_MAC_CONFIG0_INIT);

	ret = regmap_write(ne->global, GLOBAL_NETWORK_ENGINE_INTENABLE_0, 0);
	if (ret)
		return ret;

	ni_rmw(ne, NI_RX_AGG_CONFIG, NI_RX_PORT_CAL_DIS, 0);
	ret = cs_ne_port_calendar_init(ne, ports);
	if (ret)
		return ret;
	ret = cs_ne_qm_init_cfg(ne);
	if (ret)
		return ret;
	cs_ne_xram_init(ne);
	cs_ne_qm_cpu_path_init(ne);

	for (i = 0; i < 8; i++)
		ni_wr(ne, NI_RX_CNTRL_CONFIG1(i), 0);
	for (i = 3; i < 6; i++)
		ni_rmw(ne, NI_RX_CNTRL_CONFIG0(i), NI_RUNT_DROP_DIS,
		       NI_RUNT_DROP_DIS);
	for (i = 0; i < 8; i++)
		ni_wr(ne, NI_CPUXRAM_SCH_BP_CFG(i),
		      NI_XRAM_SCH_RDY_MODE | NI_XRAM_SCH_RDY_FREE_THLD);

	ni_rmw(ne, NI_PKT_LEN_CONFIG, NI_MAX_PKT_SIZE | NI_MIN_PKT_SIZE,
	       FIELD_PREP(NI_MAX_PKT_SIZE, CS_NE_MAX_PKT_LEN) |
	       FIELD_PREP(NI_MIN_PKT_SIZE, CS_NE_MIN_PKT_LEN));
	ni_rmw(ne, NI_ETH_MGMT_PT_CONFIG, GENMASK(2, 0), 3);
	ni_rmw(ne, NI_MISC_CONFIG,
	       NI_RXMIB_MODE | NI_TXMIB_MODE | NI_MC_ACCEPT_ALL,
	       NI_RXMIB_MODE | NI_TXMIB_MODE | NI_MC_ACCEPT_ALL);
	ret = cs_ne_voq_map_init(ne);
	if (ret)
		return ret;

	for (i = 0; i < CS_NE_PORTS; i++) {
		/* Keep hardware RX interrupt coalescing disabled. */
		ni_wr(ne, NI_CPUXRAM_INT_COLSC_CFG(i), 0);
		ni_wr(ne, NI_CPUXRAM_RXPKT_INTENABLE(i), 0);
		ni_wr(ne, NI_CPUXRAM_RXPKT_INTERRUPT(i), 1);
	}
	return 0;
}

/* The pending lists share the global QM FIFO and are protected by rx_lock. */
static void cs_ne_rx_enqueue(struct cs_ne *ne, struct cs_ne_rx_buf *buf)
{
	list_add_tail(&buf->pending, &ne->rx_pending[buf->pool]);
	ne->rx_pending_pools |= BIT(buf->pool);
}

static unsigned int cs_ne_qm_push_batch(struct cs_ne *ne, unsigned int pool,
					unsigned int limit)
{
	struct list_head *pending = &ne->rx_pending[pool];
	unsigned int count = 0;
	struct cs_ne_rx_buf *buf;

	lockdep_assert_held(&ne->rx_lock);
	guard(spinlock)(&ne->rx_pool[pool].lock);
	while (count < limit && !list_empty(pending)) {
		buf = list_first_entry(pending, struct cs_ne_rx_buf, pending);
		list_del_init(&buf->pending);
		buf->state = CS_NE_RX_HW;
		qm_wr(ne, QM_CPU_PATH_LINUX_SDRAM_ADDR(pool),
		      lower_32_bits(buf->dma));
		count++;
	}

	return count;
}

static void cs_ne_rx_kick_locked(struct cs_ne *ne)
{
	const unsigned int fifo_limit = 28;
	unsigned int budget = CS_NE_RX_REFILL_BUDGET;
	unsigned int slots = 0;
	unsigned long retry_delay = 0;

	lockdep_assert_held(&ne->rx_lock);
	if (ne->rx_stopping)
		return;
	while (budget && ne->rx_pending_pools) {
		unsigned int pool, limit, sent;

		if (!slots) {
			u32 status = qm_rd(ne, QM_CPU_PATH_STATUS_0);
			u32 used = FIELD_GET(QM_SDRAM_ADDR_FIFO_WR_CNT, status);

			/* The FIFO has one software producer under rx_lock. */
			if (used >= fifo_limit) {
				retry_delay = msecs_to_jiffies(1);
				break;
			}
			slots = fifo_limit - used;
		}
		pool = find_next_bit(&ne->rx_pending_pools, CS_NE_PORTS,
				     ne->rx_next_pool);
		if (pool == CS_NE_PORTS)
			pool = __ffs(ne->rx_pending_pools);

		/* Limit lock hold time and rotate across backlogged pools. */
		limit = min(slots, budget);
		limit = min_t(unsigned int, limit, CS_NE_RX_PUBLISH_BATCH);
		sent = cs_ne_qm_push_batch(ne, pool, limit);
		slots -= sent;
		budget -= sent;
		if (list_empty(&ne->rx_pending[pool]))
			ne->rx_pending_pools &= ~BIT(pool);
		ne->rx_next_pool = (pool + 1) % CS_NE_PORTS;
	}
	if (!ne->rx_pending_pools)
		return;

	/* Preserve any earlier retry when the FIFO is full. */
	if (retry_delay)
		queue_delayed_work(system_percpu_wq, &ne->rx_retry,
				   retry_delay);
	else
		mod_delayed_work(system_percpu_wq, &ne->rx_retry, 0);
}

static void cs_ne_rx_kick(struct cs_ne *ne)
{
	guard(spinlock_bh)(&ne->rx_lock);
	cs_ne_rx_kick_locked(ne);
}

static void cs_ne_rx_retry(struct work_struct *work)
{
	struct delayed_work *retry = to_delayed_work(work);
	struct cs_ne *ne = container_of(retry, struct cs_ne, rx_retry);

	cs_ne_rx_kick(ne);
}

static void cs_ne_rx_cancel_retry(void *data)
{
	struct cs_ne *ne = data;

	spin_lock_bh(&ne->rx_lock);
	ne->rx_stopping = true;
	spin_unlock_bh(&ne->rx_lock);
	cancel_delayed_work_sync(&ne->rx_retry);
}

/* Probe failures leave only pending buffers. Once RX buffers have been
 * handed to the queue manager, reclaim them only with the engine in reset.
 */
static void cs_ne_rx_cleanup(void *data)
{
	struct cs_ne_rx_buf *buf;
	struct cs_ne *ne = data;
	unsigned long index;

	cs_ne_rx_cancel_retry(ne);
	xa_for_each(&ne->rx_buffers, index, buf) {
		/* A held reset revokes hardware references. */
		if (!ne->dma_quiesced &&
		    WARN_ON_ONCE(buf->state != CS_NE_RX_PENDING))
			continue;
		xa_erase(&ne->rx_buffers, index);
		list_del_init(&buf->pending);
		dma_unmap_page(ne->dev, buf->dma, CS_NE_RX_BUF_SIZE,
			       DMA_BIDIRECTIONAL);
		__free_page(buf->page);
		kfree(buf);
	}
	if (xa_empty(&ne->rx_buffers))
		xa_destroy(&ne->rx_buffers);
}

static int cs_ne_rx_refill(struct cs_ne_port *port, int count)
{
	struct cs_ne *ne = port->ne;
	struct cs_ne_rx_buf *buf;
	int ret, i;

	for (i = 0; i < count; i++) {
		buf = kzalloc(sizeof(*buf), GFP_KERNEL);
		if (!buf)
			break;
		buf->page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!buf->page)
			goto free_buf;
		buf->cpu = page_address(buf->page);
		if (!buf->cpu)
			goto free_page;
		/* Publish the initial zeroes on non-coherent ARM as well. */
		buf->dma = dma_map_page(ne->dev, buf->page, 0,
					CS_NE_RX_BUF_SIZE, DMA_BIDIRECTIONAL);
		if (dma_mapping_error(ne->dev, buf->dma))
			goto free_page;
		/* Hardware stores a 32-bit, 4 KiB aligned buffer address. */
		if (upper_32_bits(buf->dma) ||
		    !IS_ALIGNED(buf->dma, CS_NE_RX_BUF_SIZE))
			goto unmap;
		buf->pool = port->id;
		buf->state = CS_NE_RX_PENDING;
		INIT_LIST_HEAD(&buf->pending);
		ret = xa_insert(&ne->rx_buffers, buf->dma >> CS_NE_RX_DMA_SHIFT,
				buf, GFP_KERNEL);
		if (ret)
			goto unmap;
		spin_lock_bh(&ne->rx_lock);
		cs_ne_rx_enqueue(ne, buf);
		spin_unlock_bh(&ne->rx_lock);
		continue;
unmap:
		dma_unmap_page(ne->dev, buf->dma, CS_NE_RX_BUF_SIZE,
			       DMA_BIDIRECTIONAL);
free_page:
		__free_page(buf->page);
free_buf:
		kfree(buf);
		break;
	}
	return i;
}

/* Claim every buffer before copying or recycling any part of the packet. */
static bool cs_ne_rx_claim(struct cs_ne_port *port, const dma_addr_t *dma,
			   struct cs_ne_rx_buf **bufs, unsigned int count)
{
	struct cs_ne *ne = port->ne;
	struct cs_ne_rx_buf *buf;
	unsigned int i, j;
	bool claimed = false;

	if (!count || count > CS_NE_RX_MAX_BUFS)
		return false;
	/* Remove stops NAPI before erasing the probe-time buffer mappings. */
	for (i = 0; i < count; i++)
		bufs[i] = xa_load(&ne->rx_buffers,
				  dma[i] >> CS_NE_RX_DMA_SHIFT);

	/* Only this NAPI instance consumes buffers from this pool. */
	spin_lock(&ne->rx_pool[port->id].lock);
	for (i = 0; i < count; i++) {
		buf = bufs[i];
		if (!buf || buf->dma != dma[i])
			goto out;
		if (buf->pool != port->id || buf->state != CS_NE_RX_HW)
			goto out;
		for (j = 0; j < i; j++)
			if (buf == bufs[j])
				goto out;
	}
	for (i = 0; i < count; i++)
		bufs[i]->state = CS_NE_RX_CPU;
	claimed = true;
out:
	spin_unlock(&ne->rx_pool[port->id].lock);
	return claimed;
}

static bool cs_ne_rx_range_valid(u32 off, u32 len)
{
	return off <= CS_NE_RX_BUF_SIZE && len <= CS_NE_RX_BUF_SIZE - off;
}

static void cs_ne_rx_recycle(struct cs_ne *ne, struct cs_ne_rx_buf **bufs,
			     unsigned int count, u32 sync_len,
			     struct list_head *recycled)
{
	struct cs_ne_rx_buf *buf;
	unsigned int i;

	for (i = 0; i < count; i++) {
		buf = bufs[i];
		if (!buf || WARN_ON_ONCE(buf->state != CS_NE_RX_CPU))
			continue;
		/* Even a dropped packet or an FCS-only tail can leave data. */
		memset(buf->cpu, 0, sync_len);
		dma_sync_single_for_device(ne->dev, buf->dma, sync_len,
					   DMA_BIDIRECTIONAL);
		list_add_tail(&buf->pending, recycled);
	}
}

static void cs_ne_rx_publish(struct cs_ne_port *port,
			     struct list_head *recycled)
{
	struct cs_ne *ne = port->ne;
	struct cs_ne_rx_buf *buf;

	if (list_empty(recycled))
		return;

	guard(spinlock_bh)(&ne->rx_lock);
	list_for_each_entry(buf, recycled, pending) {
		buf->state = CS_NE_RX_PENDING;
	}
	ne->rx_pending_pools |= BIT(port->id);
	list_splice_tail_init(recycled, &ne->rx_pending[port->id]);
	cs_ne_rx_kick_locked(ne);
}

static enum hrtimer_restart cs_ne_rx_retry_timer(struct hrtimer *timer)
{
	struct cs_ne_port *port = container_of(timer, struct cs_ne_port,
					       rx_retry);

	guard(spinlock_irqsave)(&port->rx_irq_lock);
	if (port->rx_retry_seq == port->rx_poll_seq &&
	    READ_ONCE(port->opened) && !READ_ONCE(port->rx_fault))
		napi_schedule(&port->napi);
	return HRTIMER_NORESTART;
}

static irqreturn_t cs_ne_rx_irq(int irq, void *data)
{
	struct cs_ne_port *port = data;
	struct cs_ne *ne = port->ne;
	u32 status;

	guard(spinlock_irqsave)(&port->rx_irq_lock);
	status = ni_rd(ne, NI_CPUXRAM_RXPKT_INTERRUPT(port->id));
	if (!status)
		return IRQ_NONE;
	ni_wr(ne, NI_CPUXRAM_RXPKT_INTENABLE(port->id), 0);
	ni_wr(ne, NI_CPUXRAM_RXPKT_INTERRUPT(port->id), status);
	if (READ_ONCE(port->opened) && !READ_ONCE(port->rx_fault))
		napi_schedule(&port->napi);
	return IRQ_HANDLED;
}

static void cs_ne_tx_stop_all(struct cs_ne *ne)
{
	int i;

	for (i = 0; i < CS_NE_PORTS; i++)
		if (ne->ports[i] && READ_ONCE(ne->ports[i]->opened))
			netif_stop_queue(ne->ports[i]->ndev);
}

static u32 cs_ne_tx_free(const struct cs_ne_txq *txq)
{
	return (txq->tail - txq->head - 1) & (CS_NE_TX_DESC_NUM - 1);
}

static void cs_ne_tx_unmap(struct cs_ne *ne, const struct cs_ne_tx_buf *buf)
{
	if (buf->page)
		dma_unmap_page(ne->dev, buf->dma, buf->len, DMA_TO_DEVICE);
	else
		dma_unmap_single(ne->dev, buf->dma, buf->len, DMA_TO_DEVICE);
}

static void cs_ne_tx_consume(struct sk_buff_head *completed)
{
	struct sk_buff *skb;

	while ((skb = __skb_dequeue(completed)))
		dev_consume_skb_any(skb);
}

static void cs_ne_tx_submit(struct cs_ne_port *port, u16 head)
{
	struct cs_ne *ne = port->ne;
	struct cs_ne_txq *txq = &ne->txq;

	WRITE_ONCE(port->tx_pending, port->tx_pending + 1);

	if (txq->head == txq->tail)
		txq->last_progress = jiffies;
	WRITE_ONCE(txq->head, head);
	writel(head, ne->dma + DMA_LSO_TXQ_WPTR(0));
}

/* Linux 6.18 keeps is_skb_wmem() private to the networking core. */
static bool cs_ne_skb_wmem(const struct sk_buff *skb)
{
	/* Only sock_wfree is exported to modules on this kernel. */
	if (skb->destructor == sock_wfree)
		return true;
	return IS_BUILTIN(CONFIG_CS7542_ETHERNET) &&
	       IS_ENABLED(CONFIG_INET) &&
	       (skb->destructor == __sock_wfree || skb->destructor == tcp_wfree);
}

/*
 * A stuck descriptor must retain its DMA mapping, but it need not keep
 * charging the sending socket. Only detach socket write accounting.
 * An extra reference pins the skb across late completion while running
 * its destructor outside the queue lock.
 */
static void cs_ne_tx_orphan_work(struct work_struct *work)
{
	struct cs_ne_txq *txq = container_of(work, struct cs_ne_txq, orphan_work);
	unsigned int i;

	for (i = 0; i < CS_NE_TX_DESC_NUM; i++) {
		struct sk_buff *skb;

		scoped_guard(spinlock_bh, &txq->lock) {
			if (!txq->fault && !txq->stalled)
				return;
			skb = txq->bufs[i].skb;
			if (skb && !skb_shared(skb) && cs_ne_skb_wmem(skb))
				skb_get(skb);
			else
				skb = NULL;
		}
		if (skb) {
			skb_orphan(skb);
			consume_skb(skb);
		}
	}
}

static void cs_ne_tx_complete(struct cs_ne *ne, struct sk_buff_head *completed)
{
	struct cs_ne_txq *txq = &ne->txq;
	struct cs_ne_tx_buf *buf;
	u16 tail = txq->tail;
	u32 rptr, count;
	int i;

	if (txq->fault)
		return;
	rptr = readl(ne->dma + DMA_LSO_TXQ_RPTR(0)) & DMA_PTR_MASK;
	count = (rptr - tail) & (CS_NE_TX_DESC_NUM - 1);
	/* Only retire submitted descriptors within the ring. */
	if (rptr >= CS_NE_TX_DESC_NUM ||
	    count > ((txq->head - tail) & (CS_NE_TX_DESC_NUM - 1))) {
		WRITE_ONCE(txq->fault, true);
		if (!txq->poll_stopping)
			schedule_work(&txq->orphan_work);
		cs_ne_tx_stop_all(ne);
		dev_err_ratelimited(ne->dev,
				    "invalid TX read pointer %#x\n", rptr);
		return;
	}
	/* RPTR advances on completion while OWN stays set. */
	while (tail != rptr) {
		buf = &txq->bufs[tail];
		if (buf->len) {
			cs_ne_tx_unmap(ne, buf);
			buf->len = 0;
		}
		if (buf->skb) {
			struct cs_ne_port *port = ne->ports[buf->port];

			WRITE_ONCE(port->tx_pending, port->tx_pending - 1);
			if (buf->packet_len)
				dev_sw_netstats_tx_add(port->ndev, 1,
						       buf->packet_len);
			__skb_queue_tail(completed, buf->skb);
			buf->skb = NULL;
		}
		tail = (tail + 1) & (CS_NE_TX_DESC_NUM - 1);
	}
	if (count) {
		txq->last_progress = jiffies;
		txq->stalled = false;
		WRITE_ONCE(txq->tail, tail);
	}
	if (txq->stopping || txq->stalled)
		return;
	if (cs_ne_tx_free(txq) < CS_NE_TX_WAKE_THRESH)
		return;
	for (i = 0; i < CS_NE_PORTS; i++)
		if (ne->ports[i] && READ_ONCE(ne->ports[i]->opened) &&
		    netif_queue_stopped(ne->ports[i]->ndev))
			netif_wake_queue(ne->ports[i]->ndev);
}

/*
 * There is no TX completion interrupt in use, so completed descriptors are
 * reaped from the RX NAPI poll and from this timer. It has to be short:
 * with HZ=100 a timer_list fires at most every 10 ms, and TCP small queues
 * then limit a socket to what it can send per tick. Called with txq->lock.
 */
static void cs_ne_tx_arm_timer(struct cs_ne_txq *txq)
{
	if (txq->poll_stopping || txq->fault)
		return;
	if (txq->tail == txq->head)
		return;

	/* Keep DMA mappings live. Late completion restores normal polling. */
	if (!txq->stalled && time_after(jiffies, txq->last_progress + 5 * HZ)) {
		txq->stalled = true;
		cs_ne_tx_stop_all(txq->ne);
		schedule_work(&txq->orphan_work);
		dev_warn_ratelimited(txq->ne->dev,
				     "no TX progress for 5 seconds\n");
	}
	if (hrtimer_is_queued(&txq->timer) &&
	    (txq->stopping || txq->stalled || !txq->slow_poll))
		return;

	txq->slow_poll = txq->stopping || txq->stalled;
	hrtimer_start(&txq->timer,
		      us_to_ktime(txq->slow_poll ? CS_NE_TX_STOP_TIMER_US :
					      CS_NE_TX_TIMER_US),
		      HRTIMER_MODE_REL_SOFT);
}

static enum hrtimer_restart cs_ne_tx_timer(struct hrtimer *t)
{
	struct cs_ne_txq *txq = container_of(t, struct cs_ne_txq, timer);
	struct sk_buff_head completed;

	__skb_queue_head_init(&completed);
	spin_lock(&txq->lock);
	cs_ne_tx_complete(txq->ne, &completed);
	cs_ne_tx_arm_timer(txq);
	spin_unlock(&txq->lock);
	cs_ne_tx_consume(&completed);
	return HRTIMER_NORESTART;
}

/* Set the stop flag under the same lock as every timer rearm. */
static void cs_ne_tx_cancel_timer(void *data)
{
	struct cs_ne_txq *txq = data;

	spin_lock_bh(&txq->lock);
	txq->stopping = true;
	txq->poll_stopping = true;
	spin_unlock_bh(&txq->lock);
	hrtimer_cancel(&txq->timer);
	cancel_work_sync(&txq->orphan_work);
}

static void cs_ne_tx_reap(struct cs_ne *ne)
{
	struct cs_ne_txq *txq = &ne->txq;

	struct sk_buff_head completed;

	if (READ_ONCE(txq->tail) == READ_ONCE(txq->head))
		return;
	__skb_queue_head_init(&completed);
	spin_lock(&txq->lock);
	cs_ne_tx_complete(ne, &completed);
	spin_unlock(&txq->lock);
	cs_ne_tx_consume(&completed);
}

static bool cs_ne_rx_in_ring(const struct cs_ne_port *port, u32 ptr)
{
	return ptr >= port->rx_first && ptr < port->rx_end;
}

static u32 cs_ne_rx_distance(const struct cs_ne_port *port, u32 from, u32 to)
{
	if (to >= from)
		return to - from;
	return port->rx_end - from + to - port->rx_first;
}

static u32 cs_ne_rx_wr(struct cs_ne_port *port)
{
	return ni_rd(port->ne, NI_CPUXRAM_CPU_STA_RX(port->id)) &
	       NI_XRAM_PTR_MASK;
}

static bool cs_ne_rx_copy(struct sk_buff *skb, const void *data, u32 len,
			  unsigned int head_len)
{
	u32 linear = min_t(u32, len, head_len - skb_headlen(skb));
	struct page *page;

	if (linear)
		skb_put_data(skb, data, linear);
	if (linear == len)
		return true;

	/* Keep the device's DMA pages in the RX pool. */
	page = alloc_page(GFP_ATOMIC | __GFP_NOWARN);
	if (!page)
		return false;
	memcpy(page_address(page), data + linear, len - linear);
	skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, page, 0,
			len - linear, PAGE_SIZE);
	return true;
}

static bool cs_ne_rx_packet(struct cs_ne_port *port, void __iomem *desc,
			    u32 w1, u32 desc_len, struct list_head *recycled)
{
	struct cs_ne_rx_buf *bufs[CS_NE_RX_MAX_BUFS];
	dma_addr_t dma[CS_NE_RX_MAX_BUFS];
	struct net_device *ndev = port->ndev;
	u32 hdre_hi, hdre_lo, pkt_size, cpu_len;
	struct cs_ne *ne = port->ne;
	u32 dma_bytes, off, total, nbufs;
	u32 sync_len = CS_NE_RX_BUF_SIZE;
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	u32 cpu_header[4];
#endif
	struct sk_buff *skb;
	u32 first_len, remaining, seg, head_len;
	unsigned int i;
	void *data;
	bool valid;

	/* Even XR_ERROR packets need a valid buffer list for recycling.
	 * NEXT_LINK alone cannot tell us which buffers to reclaim.
	 */
	if (desc_len < 16)
		return false;
	hdre_hi = readl(desc + 8);
	hdre_lo = readl(desc + 12);
	cpu_len = hdre_hi & HDRE_CPU_HEADER_HI ? 16 : 0;
	pkt_size = FIELD_GET(HDRE_PKT_SIZE, hdre_lo);
	off = CS_NE_BUF_HDR_OFF + 8 + cpu_len;
	dma_bytes = pkt_size > cpu_len ? pkt_size - cpu_len : 0;
	/* Only the two length rules in fe_rx_boundary_init() suppress
	 * the CPU header. Reject other headerless descriptors.
	 */
	if (!cpu_len && !(dma_bytes >= 3544 && dma_bytes <= 3564) &&
	    !(dma_bytes >= 7128 && dma_bytes <= 7148))
		return false;
	total = dma_bytes > ETH_FCS_LEN ? dma_bytes - ETH_FCS_LEN : 0;
	/* Use the hardware buffer count even for error descriptors. */
	nbufs = FIELD_GET(HDRE_BUF_COUNT, hdre_hi);
	if (!nbufs || nbufs > CS_NE_RX_MAX_BUFS ||
	    desc_len < CS_NE_RX_BUF_ADDR + nbufs * sizeof(u32))
		return false;

	first_len = CS_NE_BUF_DATA_END - off;
	valid = total >= ETH_HLEN && total <= CS_NE_MAX_PKT_LEN &&
		dma_bytes <= first_len + (nbufs - 1) * CS_NE_BUF_DATA_MAX;
	for (i = 0; i < nbufs; i++)
		dma[i] = readl(desc + CS_NE_RX_BUF_ADDR + i * 4) &
			 XRAM_BUF_MASK;
	if (!cs_ne_rx_claim(port, dma, bufs, nbufs))
		return false;

	/* For a single buffer, include the header, payload and FCS.
	 * Clear whole mappings on errors or when the packet spans pages.
	 */
	if (nbufs == 1 && valid && !(w1 & XR_ERROR))
		sync_len = min_t(u32, CS_NE_RX_BUF_SIZE,
				 ALIGN(off + dma_bytes, dma_get_cache_alignment()));

	for (i = 0; i < nbufs; i++)
		dma_sync_single_for_cpu(ne->dev, bufs[i]->dma, sync_len,
					DMA_BIDIRECTIONAL);

	if (!valid || (w1 & XR_ERROR)) {
		DEV_STATS_INC(ndev, rx_errors);
		goto recycle;
	}

	if (port->discard_units)
		goto drop;

	head_len = total;
	if (total + NET_SKB_PAD + NET_IP_ALIGN > SKB_WITH_OVERHEAD(PAGE_SIZE))
		head_len = CS_NE_RX_LINEAR_HEAD;
	skb = napi_alloc_skb(&port->napi, head_len);
	if (!skb)
		goto drop;
	remaining = total;
	for (i = 0; i < nbufs && remaining; i++) {
		seg = min(remaining, CS_NE_BUF_DATA_END - off);
		if (WARN_ON_ONCE(!cs_ne_rx_range_valid(off, seg)))
			break;
		data = bufs[i]->cpu + off;
		if (!cs_ne_rx_copy(skb, data, seg, head_len)) {
			dev_kfree_skb(skb);
			goto drop;
		}
		remaining -= seg;
		off = CS_NE_BUF_HDR_OFF;
	}
	if (remaining) {
		dev_kfree_skb(skb);
		DEV_STATS_INC(ndev, rx_errors);
	} else {
		dev_sw_netstats_rx_add(ndev, skb->len);
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
		if (cpu_len) {
			for (i = 0; i < ARRAY_SIZE(cpu_header); i++)
				cpu_header[i] = readl(desc + 16 + i * 4);
			if (cs7542_fe_live_wfo_receive(ne->fe_live, port->id,
						       skb, cpu_header))
				goto recycle;
		}
#endif
		skb->protocol = eth_type_trans(skb, ndev);
		/* The FE steers by ingress port, regardless of destination. */
		if (unlikely(skb->pkt_type == PACKET_OTHERHOST) &&
		    !(READ_ONCE(ndev->flags) & IFF_PROMISC) &&
		    skb->protocol != htons(ETH_P_XDSA)) {
			dev_core_stats_rx_otherhost_dropped_inc(ndev);
			kfree_skb_reason(skb, SKB_DROP_REASON_OTHERHOST);
			goto recycle;
		}
		napi_gro_receive(&port->napi, skb);
	}
recycle:
	cs_ne_rx_recycle(ne, bufs, nbufs, sync_len, recycled);
	return true;

drop:
	dev_sw_netstats_rx_add(ndev, total);
	DEV_STATS_INC(ndev, rx_dropped);
	goto recycle;
}

static u32 cs_ne_rx_poll_begin(struct cs_ne_port *port)
{
	guard(spinlock_irqsave)(&port->rx_irq_lock);
	/* Busy polling can acquire NAPI without going through the IRQ. */
	ni_wr(port->ne, NI_CPUXRAM_RXPKT_INTENABLE(port->id), 0);
	return ++port->rx_poll_seq;
}

static void cs_ne_rx_unmask(struct cs_ne_port *port, u32 rd)
{
	struct cs_ne *ne = port->ne;
	u32 irq = NI_CPUXRAM_RXPKT_INTERRUPT(port->id);
	u32 status;

	lockdep_assert_held(&port->rx_irq_lock);
	/* Clear the latched event under the mask, then check for work.
	 * A new event after the clear can raise the IRQ on unmask.
	 */
	status = ni_rd(ne, irq);
	if (status)
		ni_wr(ne, irq, status);
	if (cs_ne_rx_wr(port) != rd)
		napi_schedule(&port->napi);
	else
		ni_wr(ne, NI_CPUXRAM_RXPKT_INTENABLE(port->id), 1);
}

static void cs_ne_rx_rearm(struct cs_ne_port *port, u32 seq, u32 rd,
			   ktime_t retry_at)
{
	guard(spinlock_irqsave)(&port->rx_irq_lock);
	/* A newer NAPI poll owns the next rearm. */
	if (seq != port->rx_poll_seq || !READ_ONCE(port->opened) ||
	    READ_ONCE(port->rx_fault))
		return;

	if (retry_at) {
		/* A pending descriptor may never raise another edge. */
		port->rx_retry_seq = seq;
		hrtimer_start(&port->rx_retry, retry_at, HRTIMER_MODE_ABS_SOFT);
		return;
	}

	cs_ne_rx_unmask(port, rd);
}

static int cs_ne_rx_poll(struct napi_struct *napi, int budget)
{
	struct cs_ne_port *port = container_of(napi, struct cs_ne_port, napi);
	ktime_t retry_at = 0;
	bool fault;
	struct cs_ne *ne = port->ne;
	u32 wr, rd, next = 0, w1, units, distance, seq;
	void __iomem *desc;
	LIST_HEAD(recycled);
	int done = 0;

	if (!budget) {
		cs_ne_tx_reap(ne);
		return 0;
	}

	seq = cs_ne_rx_poll_begin(port);
	rd = port->rd;
	wr = cs_ne_rx_wr(port);
	fault = !cs_ne_rx_in_ring(port, rd) || !cs_ne_rx_in_ring(port, wr);
	while (rd != wr && done < budget) {
		if (fault || READ_ONCE(port->rx_fault))
			break;

		desc = ne->xram + rd * 8;
		w1 = readl(desc + 4);
		if (w1 & XR_OWNERSHIP) {
			if (port->rx_owned_polls < CS_NE_RX_OWN_POLLS) {
				port->rx_owned_polls++;
				retry_at = ktime_add_us(ktime_get(),
							CS_NE_RX_SETTLE_US);
			} else {
				retry_at = ktime_add_ms(ktime_get(), 1);
			}
			port->rx_tail_due = 0;
			break;
		}
		port->rx_owned_polls = 0;
		next = FIELD_GET(XR_NEXT_LINK, w1);
		if (!cs_ne_rx_in_ring(port, next) || next == rd) {
			fault = true;
			break;
		}
		distance = cs_ne_rx_distance(port, rd, next);
		if (distance > cs_ne_rx_distance(port, rd, wr) ||
		    (port->discard_units && distance > port->discard_units)) {
			fault = true;
			break;
		}
		/* XRAM can lead the DMA write to DDR. As in the vendor driver,
		 * wait at the tail unless a successor is also CPU-owned.
		 * Measure the empirical delay from observing CPU ownership of
		 * this descriptor, never from an older producer snapshot.
		 */
		if (next == wr) {
			wr = cs_ne_rx_wr(port);
			if (!cs_ne_rx_in_ring(port, wr) ||
			    cs_ne_rx_distance(port, rd, wr) < distance) {
				fault = true;
				break;
			}
		}
		if (next == wr || (readl(ne->xram + next * 8 + 4) & XR_OWNERSHIP)) {
			ktime_t now = ktime_get();

			if (!port->rx_tail_due)
				port->rx_tail_due = ktime_add_us(now, CS_NE_RX_SETTLE_US);
			if (ktime_before(now, port->rx_tail_due)) {
				retry_at = port->rx_tail_due;
				break;
			}
		}
		port->rx_tail_due = 0;
		units = (next > rd ? next : port->rx_end) - rd;
		if (!cs_ne_rx_packet(port, desc, w1, units * 8, &recycled)) {
			fault = true;
			break;
		}
		if (port->discard_units)
			port->discard_units -= distance;
		rd = next;
		done++;

		if (rd == wr && done < budget) {
			wr = cs_ne_rx_wr(port);
			fault = !cs_ne_rx_in_ring(port, rd) || !cs_ne_rx_in_ring(port, wr);
		}

		/* Return consumed slots before a busy poll fills XRAM. */
		if (done % CS_NE_RX_PUBLISH_BATCH == 0 &&
		    done < budget && rd != wr) {
			cs_ne_rx_publish(port, &recycled);
			ni_wr(ne, NI_CPUXRAM_CPU_CFG_RX(port->id), rd);
		}
	}
	if (fault && !READ_ONCE(port->rx_fault)) {
		WRITE_ONCE(port->rx_fault, true);
		DEV_STATS_INC(port->ndev, rx_errors);
		netdev_err(port->ndev,
			   "RX fault rd=%#x wr=%#x next=%#x, rebind required\n",
			   rd, wr, next);
	}
	cs_ne_rx_publish(port, &recycled);
	if (done) {
		ni_wr(ne, NI_CPUXRAM_CPU_CFG_RX(port->id), rd);
		port->rd = rd;
		cs_ne_tx_reap(ne);
	}
	if (done < budget) {
		/* ndo_stop waits for rearm after NAPI completion. */
		rcu_read_lock();
		if (napi_complete_done(napi, done))
			cs_ne_rx_rearm(port, seq, rd, retry_at);
		rcu_read_unlock();
	}
	return done;
}

static void cs_ne_tx_desc(__le32 *desc, u32 header, dma_addr_t dma,
			  u32 len, u32 total, bool sof, bool eof)
{
	u32 word0, word3;

	word3 = TX_LSO_SEGMENT_EN | CS_NE_MAX_PKT_LEN;
	if (eof && total < CS_NE_MIN_PKT_LEN)
		word3 |= TX_LSO_IP_LENFIX_EN;
	word0 = TX_DESC_OWN | FIELD_PREP(TX_DESC_LEN, len);
	if (sof)
		word0 |= TX_DESC_SOF;
	if (eof)
		word0 |= TX_DESC_EOF;

	desc[1] = cpu_to_le32(dma);
	desc[2] = cpu_to_le32(sof ? total << 16 : 0);
	desc[3] = cpu_to_le32(word3);
	desc[4] = cpu_to_le32(header);
	desc[5] = 0;
	desc[6] = 0;
	desc[7] = 0;
	dma_wmb();
	desc[0] = cpu_to_le32(word0);
}

static int cs_ne_tx_map(struct cs_ne *ne, struct sk_buff *skb,
			struct cs_ne_tx_buf *mapped, unsigned int head_len,
			unsigned int nfrags)
{
	unsigned int i, len;
	dma_addr_t dma;

	for (i = 0; i <= nfrags; i++) {
		if (i) {
			const skb_frag_t *frag = &skb_shinfo(skb)->frags[i - 1];

			len = skb_frag_size(frag);
			if (!len || len > CS_NE_MAX_PKT_LEN)
				goto unmap;
			dma = skb_frag_dma_map(ne->dev, frag, 0, len,
					       DMA_TO_DEVICE);
		} else {
			len = head_len;
			dma = dma_map_single(ne->dev, skb->data, len,
					     DMA_TO_DEVICE);
		}
		if (dma_mapping_error(ne->dev, dma))
			goto unmap;
		mapped[i] = (struct cs_ne_tx_buf) {
			.dma = dma,
			.len = len,
			.page = i != 0,
		};
	}
	return 0;

unmap:
	while (i)
		cs_ne_tx_unmap(ne, &mapped[--i]);
	return -EIO;
}

static bool cs_ne_can_scatter(const struct sk_buff *skb)
{
	/* The descriptor chain only supports page fragments. */
	if (!skb_is_nonlinear(skb) || skb_has_frag_list(skb))
		return false;

	/* All segments must fit in the reserved descriptor budget. */
	if (skb_shinfo(skb)->nr_frags > CS_NE_TX_MAX_FRAGS)
		return false;

	/* Keep the Ethernet header together and pad short frames linearly. */
	if (skb_headlen(skb) < ETH_HLEN)
		return false;

	return skb->len >= ETH_ZLEN;
}

static netdev_tx_t cs_ne_start_xmit(struct sk_buff *skb,
				    struct net_device *ndev)
{
	struct cs_ne_port *port = netdev_priv(ndev);
	u32 header = CS_NE_HDRA_CPU_PKT | FIELD_PREP(TX_HDRA_DVOQ, port->id * 8);
	struct cs_ne_tx_buf mapped[CS_NE_TX_MAX_FRAGS + 1];
	unsigned int head_len, total, nfrags = 0, i;
	struct cs_ne *ne = port->ne;
	struct cs_ne_txq *txq = &ne->txq;
	struct sk_buff_head completed;
	struct cs_ne_tx_buf *buf;
	u16 head;

	if (unlikely(skb->len > CS_NE_MAX_PKT_LEN))
		goto drop;

	/* A timestamp clone can replace user-backed fragments. */
	if (skb_orphan_frags(skb, GFP_ATOMIC))
		goto drop;

	total = skb->len;
	if (cs_ne_can_scatter(skb)) {
		nfrags = skb_shinfo(skb)->nr_frags;
		head_len = skb_headlen(skb);
	} else {
		if (skb_linearize(skb))
			goto drop;
		if (total < ETH_ZLEN) {
			if (skb_padto(skb, ETH_ZLEN))
				goto account_drop;
			total = ETH_ZLEN;
		}
		head_len = total;
	}

	if (cs_ne_tx_map(ne, skb, mapped, head_len, nfrags))
		goto drop;

	__skb_queue_head_init(&completed);
	spin_lock(&txq->lock);
	if (cs_ne_tx_free(txq) < CS_NE_TX_REAP_THRESH)
		cs_ne_tx_complete(ne, &completed);
	if (!READ_ONCE(port->opened) || txq->stopping || txq->stalled || txq->fault)
		goto busy;
	if (cs_ne_tx_free(txq) < nfrags + 2) {
		cs_ne_tx_stop_all(ne);
		goto busy;
	}

	head = txq->head;
	for (i = 0; i <= nfrags; i++) {
		buf = &txq->bufs[head];
		*buf = mapped[i];
		if (i == nfrags) {
			buf->skb = skb;
			buf->port = port->id;
			buf->packet_len = total;
		}
		cs_ne_tx_desc(txq->desc + head * 8, header, buf->dma,
			      buf->len, total, !i, i == nfrags);
		head = (head + 1) & (CS_NE_TX_DESC_NUM - 1);
	}
	skb_tx_timestamp(skb);
	dma_wmb();
	cs_ne_tx_submit(port, head);

	if (cs_ne_tx_free(txq) < CS_NE_TX_WAKE_THRESH)
		cs_ne_tx_stop_all(ne);
	cs_ne_tx_arm_timer(txq);
	spin_unlock(&txq->lock);
	cs_ne_tx_consume(&completed);
	return NETDEV_TX_OK;

busy:
	cs_ne_tx_arm_timer(txq);
	spin_unlock(&txq->lock);
	for (i = 0; i <= nfrags; i++)
		cs_ne_tx_unmap(ne, &mapped[i]);
	cs_ne_tx_consume(&completed);
	return NETDEV_TX_BUSY;

drop:
	dev_kfree_skb_any(skb);
account_drop:
	DEV_STATS_INC(ndev, tx_dropped);
	return NETDEV_TX_OK;
}

#ifdef CONFIG_CS7542_FE_LIVE_OWNER
static const struct net_device_ops cs_ne_netdev_ops;

int cs7542_ne_wfo_setup_tc(struct net_device *conduit, u32 wireless_ifindex,
			   int type, void *data, u64 *identity)
{
#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
	struct cs_ne_port *port;

	ASSERT_RTNL();
	if (!conduit || conduit->netdev_ops != &cs_ne_netdev_ops)
		return -ENODEV;
	port = netdev_priv(conduit);
	if (port->id != 1)
		return -EXDEV;
	return cs7542_ft_live_setup_wireless(port->live, wireless_ifindex,
					    type, data, identity);
#else
	return -EOPNOTSUPP;
#endif
}

int cs7542_ne_wfo_xmit(struct net_device *conduit, struct sk_buff *skb,
		       unsigned int label)
{
	struct cs_ne_port *port;
	struct cs_ne_tx_buf *buf;
	struct cs_ne_txq *txq;
	struct cs_ne *ne;
	dma_addr_t dma;
	u16 head;
	int error = -EAGAIN;

	/* No netdev_priv access until this is an actual native NE device. */
	if (!conduit || conduit->netdev_ops != &cs_ne_netdev_ops || !skb ||
	    skb_is_nonlinear(skb) || skb_is_gso(skb) ||
	    skb->len < ETH_HLEN || skb->len > CS_NE_MAX_PKT_LEN ||
	    skb->ip_summed == CHECKSUM_PARTIAL || skb_vlan_tag_present(skb) ||
	    !cs_wfo_frame(skb->data, skb->len, label))
		return -EINVAL;
	port = netdev_priv(conduit);
	if (port->id != 1)
		return -EXDEV;
	/* The caller still owns the copy on failure. */
	if (__skb_put_padto(skb, ETH_ZLEN, false))
		return -ENOMEM;
	ne = port->ne;
	txq = &ne->txq;
	spin_lock_bh(&txq->lock);
	/* Last-port close/terminal cleanup use this same lock. */
	if (!READ_ONCE(port->opened) || txq->stopping || txq->poll_stopping || txq->fault)
		goto unlock;
	/* Leave reclamation to NAPI and the timer outside wfo_tx_lock. */
	if (cs_ne_tx_free(txq) <= CS_NE_TX_WAKE_THRESH)
		goto unlock;
	dma = dma_map_single(ne->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(ne->dev, dma)) {
		error = -EIO;
		goto unlock;
	}
	/* The owned copy must not retain a wireless netdevice after its
	 * unregister. Completion only belongs to this native NE from here.
	 */
	skb->dev = conduit;
	buf = &txq->bufs[txq->head];
	buf->skb = skb;
	buf->dma = dma;
	buf->len = skb->len;
	buf->packet_len = 0;
	buf->port = port->id;
	buf->page = false;
	head = txq->head;
	cs_ne_tx_desc(txq->desc + head * 8, cs_wfo_tx_header(), dma,
		      skb->len, skb->len, true, true);
	dma_wmb();
	head = (head + 1) & (CS_NE_TX_DESC_NUM - 1);
	cs_ne_tx_submit(port, head);
	if (cs_ne_tx_free(txq) < CS_NE_TX_WAKE_THRESH)
		cs_ne_tx_stop_all(ne);
	cs_ne_tx_arm_timer(txq);
	error = 0;
unlock:
	spin_unlock_bh(&txq->lock);
	return error;
}
#endif

static void cs_ne_mac_enable(struct cs_ne_port *port, bool enable)
{
	u32 mask = NI_MAC_RX_RST | NI_MAC_TX_RST | NI_MAC_RX_EN | NI_MAC_TX_EN;
	u32 val = NI_MAC_RX_EN | NI_MAC_TX_EN;

	/* Change speed with both paths disabled and the MAC out of reset. */
	if (!enable) {
		val = NI_MAC_RX_FLOW_DISABLE | NI_MAC_TX_FLOW_DISABLE;
		mask |= val;
	}
	ni_rmw(port->ne, NI_ETH_MAC_CONFIG0(port->id), mask, val);
}

static void cs_ne_port_hw_init(struct cs_ne_port *port)
{
	struct cs_ne *ne = port->ne;
	int p = port->id;

	ni_rmw(ne, NI_ETH_INT_CONFIG1,
	       NI_INT_CFG_GE_MASK(p) | NI_PHY_MODE_GE(p) |
	       NI_RMII_CLKSRC_GE(p) | NI_TX_USE_GEFIFO_GE(p) |
	       NI_INV_CLK_OUT_GE(p),
	       NI_INT_CFG_GE(p, NI_INT_CFG_RGMII_1000) |
	       NI_TX_USE_GEFIFO_GE(p));
	ni_rmw(ne, NI_ETH_INT_CONFIG2, NI_INT_CONFIG2_GE_MASK(p), 0);
	ni_rmw(ne, NI_ETH_MAC_CONFIG0(p),
	       NI_MAC_RX_FLOW_DISABLE | NI_MAC_TX_FLOW_DISABLE,
	       NI_MAC_RX_FLOW_DISABLE | NI_MAC_TX_FLOW_DISABLE);
}

static int cs_ne_link_caps(struct cs_ne_port *port, struct device_node *np)
{
	struct phylink_config *config = &port->phylink_config;
	struct device_node *fixed;
	u32 cells[5], speed, limit = SPEED_1000;
	bool full, pause, asym;

	/* The RGMII MAC has no PCS to report in-band status. */
	if (of_property_present(np, "managed") &&
	    of_property_match_string(np, "managed", "auto") != 0)
		return -EINVAL;

	if (of_property_present(np, "max-speed") &&
	    (of_property_read_u32(np, "max-speed", &limit) ||
	     (limit != SPEED_10 && limit != SPEED_100 && limit != SPEED_1000)))
		return -EINVAL;

	config->mac_capabilities = MAC_10 | MAC_100 | MAC_1000FD;
	phylink_limit_mac_speed(config, limit);

	fixed = of_get_child_by_name(np, "fixed-link");
	if (fixed) {
		if (of_property_present(np, "phy-handle") ||
		    !of_device_is_available(fixed) ||
		    of_property_read_u32(fixed, "speed", &speed)) {
			of_node_put(fixed);
			return -EINVAL;
		}
		full = of_property_read_bool(fixed, "full-duplex");
		pause = of_property_read_bool(fixed, "pause");
		asym = of_property_read_bool(fixed, "asym-pause");
		of_node_put(fixed);
	} else {
		if (of_property_present(np, "phy-handle")) {
			if (of_property_present(np, "fixed-link"))
				return -EINVAL;
			return 0;
		}

		/* Legacy cells contain the ID, duplex, speed and PAUSE. */
		if (of_property_count_u32_elems(np, "fixed-link") !=
		    ARRAY_SIZE(cells))
			return -EINVAL;
		if (of_property_read_u32_array(np, "fixed-link", cells,
					       ARRAY_SIZE(cells)))
			return -EINVAL;
		full = cells[1];
		speed = cells[2];
		pause = cells[3];
		asym = cells[4];
	}

	if (speed > limit || (speed != SPEED_10 && speed != SPEED_100 &&
			      !(speed == SPEED_1000 && full)))
		return -EINVAL;

	/* Generated PAUSE frames would share a source address prefix.
	 * An asymmetric-only fixed partner permits RX but never TX.
	 */
	if (full && asym && !pause)
		config->mac_capabilities |= MAC_SYM_PAUSE | MAC_ASYM_PAUSE;

	return 0;
}

static void cs_ne_mac_config(struct phylink_config *config, unsigned int mode,
			     const struct phylink_link_state *state)
{
}

static void cs_ne_mac_link_down(struct phylink_config *config,
				unsigned int mode, phy_interface_t interface)
{
	struct cs_ne_port *port = container_of(config, struct cs_ne_port,
					       phylink_config);

	cs_ne_mac_enable(port, false);
}

static void cs_ne_mac_link_up(struct phylink_config *config,
			      struct phy_device *phy, unsigned int mode,
			      phy_interface_t interface, int speed, int duplex,
			      bool tx_pause, bool rx_pause)
{
	struct cs_ne_port *port = container_of(config, struct cs_ne_port,
					       phylink_config);
	struct cs_ne *ne = port->ne;
	int p = port->id;
	u32 val = 0;

	cs_ne_mac_enable(port, false);
	if (speed == SPEED_10)
		val |= NI_MAC_SPEED_10;
	if (duplex != DUPLEX_FULL)
		val |= NI_MAC_HALF_DUPLEX;
	val |= NI_MAC_TX_FLOW_DISABLE;
	if (!rx_pause)
		val |= NI_MAC_RX_FLOW_DISABLE;
	ni_rmw(ne, NI_ETH_MAC_CONFIG0(p),
	       NI_MAC_SPEED_10 | NI_MAC_HALF_DUPLEX | NI_MAC_RX_FLOW_DISABLE |
	       NI_MAC_TX_FLOW_DISABLE, val);
	ni_rmw(ne, NI_ETH_INT_CONFIG1, NI_INT_CFG_GE_MASK(p),
	       NI_INT_CFG_GE(p, speed == SPEED_1000 ? NI_INT_CFG_RGMII_1000 :
			     NI_INT_CFG_RGMII_100));
	ni_rmw(ne, NI_ETH_INT_CONFIG2, NI_INT_CONFIG2_GE_MASK(p),
	       NI_TX_INTF_LP_TIME_GE(p));
	cs_ne_mac_enable(port, true);
}

static const struct phylink_mac_ops cs_ne_phylink_ops = {
	.mac_config = cs_ne_mac_config,
	.mac_link_down = cs_ne_mac_link_down,
	.mac_link_up = cs_ne_mac_link_up,
};

static int cs_ne_open(struct net_device *ndev)
{
	struct cs_ne_port *port = netdev_priv(ndev);
	struct cs_ne *ne = port->ne;
	unsigned long flags;
	u32 wr;
	int ret;

	if (hrtimer_resolution > CS_NE_RX_SETTLE_US * NSEC_PER_USEC)
		netdev_warn_once(ndev,
				 "coarse timers limit RX and TX polling\n");

	/* RTNL also protects the final probe activation. */
	if (ne->rx_stopping)
		return -ENODEV;
	if (READ_ONCE(ne->txq.fault))
		return -EIO;
	/* Late completions from a timed-out close are reaped by the timer. */
	if (READ_ONCE(port->tx_pending))
		return -EBUSY;
	/* Open does not reset XRAM or rebuild the DMA buffer pools. */
	if (READ_ONCE(port->rx_fault))
		return -EIO;

	port->rd = ni_rd(ne, NI_CPUXRAM_CPU_CFG_RX(port->id)) &
		   NI_XRAM_PTR_MASK;
	wr = cs_ne_rx_wr(port);
	if (!cs_ne_rx_in_ring(port, port->rd) || !cs_ne_rx_in_ring(port, wr))
		return -EIO;
	/* Recycle packets left from the previous open through normal NAPI. */
	port->discard_units = cs_ne_rx_distance(port, port->rd, wr);

	ret = phylink_of_phy_connect(port->phylink, port->np, 0);
	if (ret) {
		netdev_err(ndev, "phylink connect failed: %d\n", ret);
		return ret;
	}

	port->rx_owned_polls = 0;
	port->rx_tail_due = 0;
	/* Invalidate an old completion after a failed open. */
	spin_lock_irqsave(&port->rx_irq_lock, flags);
	port->rx_poll_seq++;
	spin_unlock_irqrestore(&port->rx_irq_lock, flags);
	napi_enable(&port->napi);
	ret = request_irq(port->irq, cs_ne_rx_irq, 0, ndev->name, port);
	if (ret)
		goto err_disable_napi;

	spin_lock_bh(&ne->txq.lock);
	if (ne->txq.fault) {
		spin_unlock_bh(&ne->txq.lock);
		ret = -EIO;
		goto err_free_irq;
	}
	WRITE_ONCE(port->opened, true);
	ne->txq.stopping = false;
	cs_ne_tx_arm_timer(&ne->txq);
	/* A concurrent TX fault must be able to stop this queue permanently. */
	if (!ne->txq.stalled && cs_ne_tx_free(&ne->txq) >= CS_NE_TX_WAKE_THRESH)
		netif_start_queue(ndev);
	else
		netif_stop_queue(ndev);
	spin_unlock_bh(&ne->txq.lock);
	spin_lock_irqsave(&port->rx_irq_lock, flags);
	ni_wr(ne, NI_CPUXRAM_RXPKT_INTENABLE(port->id), 0);
	ni_wr(ne, NI_CPUXRAM_RXPKT_INTERRUPT(port->id), 1);
	spin_unlock_irqrestore(&port->rx_irq_lock, flags);
	/* A packet queued while down need not produce a new interrupt edge.
	 * Poll once with interrupts masked; NAPI completion rearms them.
	 */
	local_bh_disable();
	napi_schedule(&port->napi);
	local_bh_enable();
	phylink_start(port->phylink);
	return 0;

err_free_irq:
	free_irq(port->irq, port);
err_disable_napi:
	napi_disable(&port->napi);
	phylink_disconnect_phy(port->phylink);
	return ret;
}

/* Call only after all producers have stopped. RPTR retires TX mappings. */
static int cs_ne_wait_tx(struct cs_ne *ne, unsigned int q, u32 head)
{
	u32 val;

	return readl_poll_timeout(ne->dma + DMA_LSO_TXQ_RPTR(q), val,
				  (val & DMA_PTR_MASK) == head, 20,
				  CS_NE_DRAIN_TIMEOUT_US);
}

static int cs_ne_stop(struct net_device *ndev)
{
	struct cs_ne_port *port = netdev_priv(ndev);
	struct cs_ne *ne = port->ne;
	struct cs_ne_txq *txq = &ne->txq;
	u32 pending;
	bool last = true;
	int i, ret;

	/* Block queue wakeups before waiting for ndo_start_xmit. */
	spin_lock_bh(&txq->lock);
	WRITE_ONCE(port->opened, false);
	for (i = 0; i < CS_NE_PORTS; i++)
		if (ne->ports[i] && READ_ONCE(ne->ports[i]->opened))
			last = false;
	if (last)
		txq->stopping = true;
	spin_unlock_bh(&txq->lock);
	netif_tx_disable(ndev);

	/* Other ports may keep producing and wrap the ring while we wait. */
	if (last)
		ret = cs_ne_wait_tx(ne, 0, txq->head);
	else
		ret = read_poll_timeout(READ_ONCE, pending, !pending, 20,
					CS_NE_DRAIN_TIMEOUT_US,
					false, port->tx_pending);
	if (ret)
		netdev_warn(ndev, "TX still pending on close\n");
	phylink_stop(port->phylink);
	scoped_guard(spinlock_irqsave, &port->rx_irq_lock)
		ni_wr(ne, NI_CPUXRAM_RXPKT_INTENABLE(port->id), 0);
	free_irq(port->irq, port);
	napi_disable(&port->napi);
	synchronize_net();
	hrtimer_cancel(&port->rx_retry);
	phylink_disconnect_phy(port->phylink);
	if (last) {
		struct sk_buff_head completed;

		__skb_queue_head_init(&completed);
		/* Reap confirmed completions after NAPI stops. Keep polling
		 * until the ring is empty. Retain DMA mappings until
		 * completion or reset.
		 */
		spin_lock_bh(&txq->lock);
		cs_ne_tx_complete(ne, &completed);
		cs_ne_tx_arm_timer(txq);
		spin_unlock_bh(&txq->lock);
		cs_ne_tx_consume(&completed);
	}
	return 0;
}

static int cs_ne_eth_ioctl(struct net_device *ndev, struct ifreq *ifr, int cmd)
{
	struct cs_ne_port *port = netdev_priv(ndev);

	return phylink_mii_ioctl(port->phylink, ifr, cmd);
}

static int cs_ne_get_link_ksettings(struct net_device *ndev,
				    struct ethtool_link_ksettings *cmd)
{
	struct cs_ne_port *port = netdev_priv(ndev);

	return phylink_ethtool_ksettings_get(port->phylink, cmd);
}

static int cs_ne_set_link_ksettings(struct net_device *ndev,
				    const struct ethtool_link_ksettings *cmd)
{
	struct cs_ne_port *port = netdev_priv(ndev);
	struct ethtool_link_ksettings settings = {};
	int ret;

	/* An external PHY is attached only between open and stop. */
	if (!netif_running(ndev) && of_property_present(port->np, "phy-handle"))
		return -ENETDOWN;

	/* Phylink masks advertisements, but a forced mode has none. */
	if (ndev->phydev && cmd->base.autoneg == AUTONEG_DISABLE) {
		ret = phylink_ethtool_ksettings_get(port->phylink, &settings);
		if (ret)
			return ret;
		if (!phy_check_valid(cmd->base.speed, cmd->base.duplex,
				     settings.link_modes.supported))
			return -EINVAL;
	}

	return phylink_ethtool_ksettings_set(port->phylink, cmd);
}

static int cs_ne_nway_reset(struct net_device *ndev)
{
	struct cs_ne_port *port = netdev_priv(ndev);

	if (!netif_running(ndev))
		return -ENETDOWN;
	if (!ndev->phydev || ndev->phydev->autoneg != AUTONEG_ENABLE)
		return -EOPNOTSUPP;

	return phylink_ethtool_nway_reset(port->phylink);
}

static void cs_ne_get_pauseparam(struct net_device *ndev,
				 struct ethtool_pauseparam *pause)
{
	struct cs_ne_port *port = netdev_priv(ndev);
	u32 value = ni_rd(port->ne, NI_ETH_MAC_CONFIG0(port->id));

	pause->autoneg = 0;
	pause->rx_pause = !(value & NI_MAC_RX_FLOW_DISABLE);
	pause->tx_pause = !(value & NI_MAC_TX_FLOW_DISABLE);
}

static const struct ethtool_ops cs_ne_ethtool_ops = {
	.get_ts_info = ethtool_op_get_ts_info,
	.get_pauseparam = cs_ne_get_pauseparam,
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = cs_ne_get_link_ksettings,
	.set_link_ksettings = cs_ne_set_link_ksettings,
	.nway_reset = cs_ne_nway_reset,
};

#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
static int cs_ne_live_setup_tc(struct net_device *dev, enum tc_setup_type type,
			       void *data)
{
	struct cs_ne_port *port = netdev_priv(dev);

	return cs7542_ft_live_setup(port->live, type, data);
}

static ssize_t private_ft_live_show(struct device *dev,
				    struct device_attribute *attr, char *buffer)
{
	struct cs_ne_port *port = netdev_priv(to_net_dev(dev));

	return cs7542_ft_live_format(port->live, buffer);
}

static DEVICE_ATTR_RO(private_ft_live);
static struct attribute *cs_live_attrs[] = { &dev_attr_private_ft_live.attr,
					     NULL };
static const struct attribute_group cs_live_group = { .attrs = cs_live_attrs };
#endif

static void cs_ne_set_rx_mode(struct net_device *ndev)
{
	/* The core updates IFF_PROMISC synchronously. NI accepts all multicast. */
}

static const struct net_device_ops cs_ne_netdev_ops = {
	.ndo_set_rx_mode = cs_ne_set_rx_mode,
#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
	.ndo_setup_tc = cs_ne_live_setup_tc,
#endif
	.ndo_open = cs_ne_open,
	.ndo_stop = cs_ne_stop,
	.ndo_start_xmit = cs_ne_start_xmit,
	/* The FE CPU path steers by ingress port. The NI prefix is shared. */
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_eth_ioctl = cs_ne_eth_ioctl,
};

static void cs_ne_port_quiesce(struct cs_ne_port *port)
{
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	cs7542_fe_live_unbind(port->ne->fe_live, port->ndev, port->id);
#endif
#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
	/*
	 * Drain callbacks before unregister stops the port and owner.
	 * The FE API rejects later MMIO after terminal/reset.
	 */
	if (cs7542_ft_live_quiesce(port->live))
		dev_err(port->ne->dev,
			"live provider withdrawal uncertain; retained module pin\n");
#endif
}

static void cs_ne_port_cleanup(void *data)
{
	struct cs_ne_port *port = data;

	if (!port->ne->hw_cleanup_done)
		cs_ne_port_quiesce(port);
	if (port->registered)
		unregister_netdev(port->ndev);
	hrtimer_cancel(&port->rx_retry);
#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
	cs7542_ft_live_put(port->live);
	port->live = NULL;
#endif
	phylink_destroy(port->phylink);
	netif_napi_del(&port->napi);
	port->ndev->dev.of_node = NULL;
	of_node_put(port->np);
	/* The shared completion poll can outlive a closed port. */
	spin_lock_bh(&port->ne->txq.lock);
	port->ne->ports[port->id] = NULL;
	spin_unlock_bh(&port->ne->txq.lock);
}

static int cs_ne_cache_addresses(struct cs_ne *ne)
{
	unsigned int present = 0;
	int ret;
	u32 id;

	for_each_available_child_of_node_scoped(ne->dev->of_node, np) {
		if (!of_node_name_eq(np, "ethernet-port"))
			continue;
		ret = of_property_read_u32(np, "reg", &id);
		if (ret || id >= CS_NE_PORTS || (present & BIT(id)))
			return -EINVAL;
		present |= BIT(id);

		ret = of_get_mac_address(np, ne->addresses[id]);
		if (ret == -EPROBE_DEFER)
			return ret;
		if (ret) {
			eth_random_addr(ne->addresses[id]);
			ne->random_addresses |= BIT(id);
		}
	}

	return present ? (int)present : -ENODEV;
}

static int cs_ne_probe_port(struct cs_ne *ne, struct device_node *np)
{
	struct device *dev = ne->dev;
	struct cs_ne_port *port;
	struct net_device *ndev;
	char irqname[8];
	u32 id, max_mtu;
	int i, ret;

	ret = of_property_read_u32(np, "reg", &id);
	if (ret || id >= CS_NE_PORTS || ne->ports[id]) {
		dev_err(dev, "%pOF: bad port reg\n", np);
		return -EINVAL;
	}

	ndev = devm_alloc_etherdev(dev, sizeof(*port));
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, dev);
	port = netdev_priv(ndev);
	port->ne = ne;
	port->ndev = ndev;
	port->id = id;
	spin_lock_init(&port->rx_irq_lock);
	for (i = 0; i < id; i++)
		port->rx_first += cs_ne_xram_rx_units[i];
	port->rx_end = port->rx_first + cs_ne_xram_rx_units[id];

	snprintf(irqname, sizeof(irqname), "eth%u", id);
	port->irq = platform_get_irq_byname(to_platform_device(dev), irqname);
	if (port->irq < 0)
		return port->irq;

	ret = of_get_phy_mode(np, &port->interface);
	if (ret)
		return ret;
	if (!phy_interface_mode_is_rgmii(port->interface))
		return dev_err_probe(dev, -EINVAL,
				     "%pOF: expected RGMII\n", np);
	ret = cs_ne_link_caps(port, np);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%pOF: unsupported RGMII link\n", np);

	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = CS_NE_MAX_PKT_LEN - ETH_HLEN - ETH_FCS_LEN - 16;
	if (of_property_present(np, "max-frame-size")) {
		ret = of_property_read_u32(np, "max-frame-size", &max_mtu);
		if (ret || max_mtu < ndev->min_mtu)
			return dev_err_probe(dev, -EINVAL,
					     "%pOF: invalid max-frame-size\n", np);
		ndev->max_mtu = min(ndev->max_mtu, max_mtu);
		ndev->mtu = min(ndev->mtu, ndev->max_mtu);
	}

	eth_hw_addr_set(ndev, ne->addresses[id]);
	if (ne->random_addresses & BIT(id))
		ndev->addr_assign_type = NET_ADDR_RANDOM;

	port->np = of_node_get(np);
	ndev->dev.of_node = port->np;
	/* Completion and transmit use the shared TX lock in softirq context. */
	ndev->priv_flags |= IFF_DISABLE_NETPOLL;
	/* Each outstanding skb needs its own completion list links. */
	ndev->priv_flags &= ~IFF_TX_SKB_SHARING;
	ndev->netdev_ops = &cs_ne_netdev_ops;
	ndev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	ndev->ethtool_ops = &cs_ne_ethtool_ops;
	ndev->hw_features = NETIF_F_SG;
	ndev->features = NETIF_F_SG;
	ndev->vlan_features = NETIF_F_SG;
	hrtimer_setup(&port->rx_retry, cs_ne_rx_retry_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS_SOFT);
	netif_napi_add(ndev, &port->napi, cs_ne_rx_poll);

	port->phylink_config.dev = &ndev->dev;
	port->phylink_config.type = PHYLINK_NETDEV;
	phy_interface_set_rgmii(port->phylink_config.supported_interfaces);
	port->phylink = phylink_create(&port->phylink_config,
				       of_fwnode_handle(np), port->interface,
				       &cs_ne_phylink_ops);
	if (IS_ERR(port->phylink)) {
		ret = PTR_ERR(port->phylink);
		netif_napi_del(&port->napi);
		ndev->dev.of_node = NULL;
		of_node_put(port->np);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, cs_ne_port_cleanup, port);
	if (ret)
		return ret;

#ifdef CONFIG_CS7542_FT_LIVE_BRIDGE
	if (id == 1) {
		port->live = cs7542_ft_live_create(ndev, id);
		if (IS_ERR(port->live)) {
			ret = PTR_ERR(port->live);
			port->live = NULL;
			return ret;
		}
		ndev->sysfs_groups[0] = &cs_live_group;
	}
#endif

	cs_ne_port_hw_init(port);
	spin_lock_bh(&ne->txq.lock);
	ne->ports[id] = port;
	spin_unlock_bh(&ne->txq.lock);

	if (cs_ne_rx_refill(port, cs_ne_rx_pool_size[id]) !=
	    cs_ne_rx_pool_size[id])
		return -ENOMEM;

	return 0;
}

/*
 * On teardown, keep each block in reset even if another assertion fails.
 * Continue through the DMA and XRAM controls to stop as much of the
 * datapath as possible before leaving any live mappings pinned.
 */
static int cs_ne_assert_resets(struct cs_ne *ne)
{
	int first = 0, ret, i;

	for (i = 0; i < CS_NE_NUM_RESETS; i++) {
		ret = reset_control_assert(ne->resets[i].rstc);
		if (ret && !first)
			first = ret;
	}
	return first;
}

/* A previous driver may have left the blocks in reset. In that case
 * even reading their registers is unsafe. The firmware may use more
 * LSO queues than the single queue used by this driver.
 */
static int cs_ne_drain(struct cs_ne *ne)
{
	int ni, dma, qm, i, ret;
	u32 head, val;

	ni = reset_control_status(ne->resets[CS_NE_RST_NI].rstc);
	if (ni < 0)
		return ni;
	dma = reset_control_status(ne->resets[CS_NE_RST_DMA].rstc);
	if (dma < 0)
		return dma;
	qm = reset_control_status(ne->resets[CS_NE_RST_QM].rstc);
	if (qm < 0)
		return qm;

	if (!ni) {
		for (i = 0; i < CS_NE_PORTS; i++)
			ni_rmw(ne, NI_ETH_MAC_CONFIG0(i), NI_MAC_RX_EN, 0);
		/* Keep the TX paths open until all DMA queues have drained. */
		ni_rmw(ne, NI_CPUXRAM_CFG, NI_CPUXRAM_RX_PKT_DIS,
		       NI_CPUXRAM_RX_PKT_DIS);
		ni_rd(ne, NI_CPUXRAM_CFG);
	}

	if (!dma && (readl(ne->dma + DMA_LSO_TXDMA_CONTROL) & DMA_ENABLE)) {
		for (i = 0; i < CS_NE_LSO_TX_QUEUES; i++) {
			val = readl(ne->dma + DMA_LSO_TXQ_CONTROL(i));
			if (!(val & DMA_ENABLE))
				continue;
			head = readl(ne->dma + DMA_LSO_TXQ_WPTR(i));
			head &= DMA_PTR_MASK;
			ret = cs_ne_wait_tx(ne, i, head);
			if (ret) {
				/* AXI writes may still be pending. */
				dev_err(ne->dev,
					"TXQ %d stalled, reset skipped\n", i);
				return ret;
			}
			writel(0, ne->dma + DMA_LSO_TXQ_CONTROL(i));
		}
	}

	if (!ni) {
		ni_rmw(ne, NI_CPUXRAM_CFG, NI_CPUXRAM_PKT_DIS_MASK,
		       NI_CPUXRAM_PKT_DIS_MASK);
		ni_rd(ne, NI_CPUXRAM_CFG);
	}

	if (!dma) {
		writel(0, ne->dma + DMA_LSO_RXDMA_CONTROL);
		writel(0, ne->dma + DMA_LSO_TXDMA_CONTROL);
		readl(ne->dma + DMA_LSO_TXDMA_CONTROL);
	}

	if (qm)
		return 0;

	/* The address FIFO and VOQ flush status cover QM work only.
	 * Keep all mappings until the subsequent reset has succeeded.
	 */
	ret = readl_poll_timeout(ne->qm + QM_CPU_PATH_STATUS_0, val,
				 !(val & QM_SDRAM_ADDR_FIFO_WR_CNT), 20,
				 CS_NE_DRAIN_TIMEOUT_US);
	if (ret)
		return ret;
	return readl_poll_timeout(ne->qm + QM_FLUSH_STATUS, val,
				  !(val & (QM_FLUSH_ACTIVE |
					   QM_FLUSH_FIFO_CNT)),
				  20, CS_NE_DRAIN_TIMEOUT_US);
}

static void cs_ne_free_buffers(struct cs_ne *ne)
{
	struct cs_ne_txq *txq = &ne->txq;
	struct cs_ne_tx_buf *buf;
	int i;

	cs_ne_rx_cleanup(ne);
	for (i = 0; i < CS_NE_TX_DESC_NUM; i++) {
		buf = &txq->bufs[i];
		if (buf->len) {
			cs_ne_tx_unmap(ne, buf);
			buf->len = 0;
		}
	}
	/* A wrapped packet can have its final descriptor at index zero. */
	for (i = 0; i < CS_NE_TX_DESC_NUM; i++) {
		buf = &txq->bufs[i];
		if (buf->skb) {
			dev_kfree_skb_any(buf->skb);
			buf->skb = NULL;
		}
	}
	if (txq->desc) {
		dma_free_coherent(ne->dev, CS_NE_TX_DESC_NUM * 32,
				  txq->desc, txq->desc_dma);
		txq->desc = NULL;
	}
}

/* Device teardown releases devres even if the engine failed to stop. */
static LIST_HEAD(cs_ne_pinned);
static DEFINE_MUTEX(cs_ne_pinned_lock);

/* After unbind there is no device PM callback to protect pinned DMA. */
static int cs_ne_pinned_pm(struct notifier_block *nb, unsigned long action, void *data)
{
	switch (action) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		return notifier_from_errno(-EBUSY);
	default:
		return NOTIFY_DONE;
	}
}

static void cs_ne_reclaim_buffers(struct device *dev)
{
	struct cs_ne *ne;

	/* Only a successful drain and reset of this device revokes DMA. */
	mutex_lock(&cs_ne_pinned_lock);
	list_for_each_entry(ne, &cs_ne_pinned, pinned_node) {
		if (ne->dev != dev)
			continue;

		list_del(&ne->pinned_node);
		mutex_unlock(&cs_ne_pinned_lock);

		if (ne->pinned_pm.notifier_call)
			unregister_pm_notifier(&ne->pinned_pm);
		ne->dma_quiesced = true;
		cs_ne_free_buffers(ne);
		kfree(ne);
		put_device(dev);
		module_put(THIS_MODULE);
		return;
	}
	mutex_unlock(&cs_ne_pinned_lock);
}

static void cs_ne_context_release(void *data)
{
	struct cs_ne *ne = data;

	if (ne->dma_pinned) {
		unsigned int i;

		/* Release socket accounting without freeing live DMA buffers.
		 * Other destructors may return storage to the producer.
		 */
		for (i = 0; i < CS_NE_TX_DESC_NUM; i++) {
			struct sk_buff *skb = ne->txq.bufs[i].skb;

			if (skb && !skb_shared(skb) && cs_ne_skb_wmem(skb))
				skb_orphan(skb);
		}

		/* Reclaim drops the module reference acquired before probe. */
		get_device(ne->dev);
		ne->pinned_pm.notifier_call = cs_ne_pinned_pm;
		if (register_pm_notifier(&ne->pinned_pm)) {
			ne->pinned_pm.notifier_call = NULL;
			dev_crit(ne->dev, "cannot block sleep with active DMA\n");
		}
		scoped_guard(mutex, &cs_ne_pinned_lock)
			list_add(&ne->pinned_node, &cs_ne_pinned);
		dev_err(ne->dev, "DMA buffers retained until engine reset\n");
		return;
	}
	kfree(ne);
	module_put(THIS_MODULE);
}

#ifdef CONFIG_CS7542_FE_LIVE_OWNER
static void cs_ne_live_release(void *data)
{
	struct cs_ne *ne = data;

	cs7542_fe_live_stop(ne->fe_live);
	cs7542_fe_live_put(ne->fe_live);
	ne->fe_live = NULL;
}

#endif

/* All ports/IRQs/NAPI have been removed before this action runs. */
static void cs_ne_hw_cleanup(void *data)
{
	struct cs_ne *ne = data;
	struct cs_ne_txq *txq = &ne->txq;
	int ret;

	if (ne->hw_cleanup_done)
		return;
	ne->hw_cleanup_done = true;
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	/* Port cleanup drained the bridge before the owner becomes terminal. */
	cs7542_fe_live_stop(ne->fe_live);
#endif
	cs_ne_rx_cancel_retry(ne);
	cs_ne_tx_cancel_timer(txq);
	if (ne->hw_active) {
		ret = cs_ne_drain(ne);
		if (ret) {
			ne->dma_pinned = true;
			dev_err(ne->dev,
				"failed to drain network engine: %d\n", ret);
			return;
		}
	}

	/* The entire owned NE + LSO/SSP domain stays reset through release. */
	ret = cs_ne_assert_resets(ne);
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	if (!ret)
		cs7542_fe_live_reset_done(ne->fe_live);
#endif
	if (ret && ne->hw_active) {
		ne->dma_pinned = true;
		return;
	}
	ne->dma_quiesced = !ret;
	ne->hw_active = false;
	cs_ne_free_buffers(ne);
}

static void cs_ne_remove(struct platform_device *pdev)
{
	struct cs_ne *ne = platform_get_drvdata(pdev);
	LIST_HEAD(unregister);
	int i;

	if (!ne || ne->hw_cleanup_done)
		return;

	for (i = 0; i < CS_NE_PORTS; i++)
		if (ne->ports[i])
			cs_ne_port_quiesce(ne->ports[i]);

	/* Release pending skbs before rtnl_unlock() waits for netdev refs. */
	rtnl_lock();
	for (i = 0; i < CS_NE_PORTS; i++) {
		struct cs_ne_port *port = ne->ports[i];

		if (!port || !port->registered)
			continue;
		unregister_netdevice_queue(port->ndev, &unregister);
		port->registered = false;
	}
	unregister_netdevice_many(&unregister);
	devm_release_action(ne->dev, cs_ne_hw_cleanup, ne);
	rtnl_unlock();

	/* phylink_destroy() can take RTNL. */
	for (i = 0; i < CS_NE_PORTS; i++)
		if (ne->ports[i])
			devm_release_action(ne->dev, cs_ne_port_cleanup,
					    ne->ports[i]);
	platform_set_drvdata(pdev, NULL);
}

static void cs_ne_shutdown(struct platform_device *pdev)
{
	struct cs_ne *ne = platform_get_drvdata(pdev);

	cs_ne_remove(pdev);
	if (ne && ne->dma_pinned)
		dev_crit(&pdev->dev, "DMA still active at shutdown\n");
}

static void __iomem *cs_ne_iomap(struct platform_device *pdev, const char *name,
				 size_t minimum_size)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || resource_size(res) < minimum_size)
		return IOMEM_ERR_PTR(-EINVAL);
	return devm_ioremap_resource(&pdev->dev, res);
}

#ifdef CONFIG_CS7542_FE_LIVE_OWNER
#define NI_RX_FIFO_STAT			0x0a8
#define FE_DBG_PP			0x218
#define FE_DBG_PP_CNTR			0x21c
#define FE_PE_CONFIG			0x220
#define   FE_PE_CONFIG_DEFAULT		0x10d8
#define FE_PE_DEBUG			0x250
#define QM_CPU_PATH_FREE_BUFFERS(i)	(0x084 + (i) * 4)
#define QM_CPU_PATH_BUFFERS(i)		(0x094 + (i) * 4)
#define TM_BM_CONFIG_0			0x000
#define TM_BM_STATUS_1			0x008
#define TM_BM_STATUS_2			0x00c
#define TM_BM_INT_STATUS_1		0x068

struct cs_ne_retire_gate {
	struct hrtimer timer;
	struct cs_ne *ne;
	u32 saved;
	bool active;
	int restore_error;
};

/* Gate state and its only register are serialized by the NI lock. */
static void cs_ne_retire_restore(struct cs_ne_retire_gate *gate)
{
	lockdep_assert_held(&gate->ne->ni_lock);
	ni_wr(gate->ne, NI_RX_AGG_CONFIG, gate->saved);
	if (ni_rd(gate->ne, NI_RX_AGG_CONFIG) != gate->saved)
		gate->restore_error = -EIO;
	WRITE_ONCE(gate->active, false);
}

static enum hrtimer_restart cs_ne_retire_timeout(struct hrtimer *timer)
{
	struct cs_ne_retire_gate *gate = container_of(timer,
		struct cs_ne_retire_gate, timer);
	unsigned long flags;

	raw_spin_lock_irqsave(&gate->ne->ni_lock, flags);
	if (gate->active)
		cs_ne_retire_restore(gate);
	raw_spin_unlock_irqrestore(&gate->ne->ni_lock, flags);
	return HRTIMER_NORESTART;
}

/*
 * After a verified lookup cut, pause common NI admission while old FE work
 * completes. IRQs/NAPI must remain runnable to return RX buffers. A hard timer
 * restores admission if this sleeping task loses its deadline. This fixed
 * profile check is not a general DMA shutdown or engine reset primitive.
 */
static int cs_ne_fe_retire_quiet(void *context, u64 end_us)
{
	struct cs_ne *ne = context;
	struct cs_ne_retire_gate gate = { .ne = ne };
	struct cs_fe_retire_sample sample;
	u16 pools[8] = {};
	unsigned long flags;
	u64 began, deadline, stable = 0;
	u32 previous = 0;
	unsigned int i;
	int error = -EAGAIN;
	bool tx_empty;

	if (!ne->hw_active || ne->hw_cleanup_done)
		return -EAGAIN;
	/* Endpoint removal has fenced its producers and drained CPU readers.
	 * Do not mistake an empty fabric for completion of an older frame still
	 * waiting in the Linux TX DMA ring. Other live producers may resume after
	 * this check; the retired endpoint cannot publish another descriptor.
	 */
	spin_lock_bh(&ne->txq.lock);
	tx_empty = !ne->txq.stopping && !ne->txq.poll_stopping &&
		   !ne->txq.fault && ne->txq.head == ne->txq.tail;
	spin_unlock_bh(&ne->txq.lock);
	if (!tx_empty)
		return -EAGAIN;
	for (i = 0; i < CS_NE_PORTS; i++)
		if (ne->ports[i])
			pools[i] = cs_ne_rx_pool_size[i];
	hrtimer_setup_on_stack(&gate.timer, cs_ne_retire_timeout,
			       CLOCK_MONOTONIC, HRTIMER_MODE_ABS_HARD);
	if (hrtimer_resolution > NSEC_PER_USEC) {
		destroy_hrtimer_on_stack(&gate.timer);
		return -EAGAIN;
	}
	raw_spin_lock_irqsave(&ne->ni_lock, flags);
	gate.saved = ni_rd(ne, NI_RX_AGG_CONFIG);
	began = ktime_get_ns();
	deadline = min(end_us, div_u64(began, NSEC_PER_USEC) + 2000) * NSEC_PER_USEC;
	if ((gate.saved & (NI_RX_PORT_CAL_DIS | NI_RX_FIFO_DIS | NI_RX_FIFO_SRST)) ||
	    readl(ne->fe + FE_PE_CONFIG) != FE_PE_CONFIG_DEFAULT ||
	    readl(ne->tm + TM_BM_CONFIG_0) ||
	    (qm_rd(ne, QM_CONFIG_1) &
	     (QM_MEM_CONFIG | QM_CPU_BANKS | QM_PAGING_SIZE)) != QM_CONFIG_1_LINUX ||
	    began >= deadline)
		goto unlock;
	WRITE_ONCE(gate.active, true);
	hrtimer_start(&gate.timer, ns_to_ktime(deadline), HRTIMER_MODE_ABS_HARD);
	ni_wr(ne, NI_RX_AGG_CONFIG, gate.saved | NI_RX_PORT_CAL_DIS);
	if (ni_rd(ne, NI_RX_AGG_CONFIG) != (gate.saved | NI_RX_PORT_CAL_DIS)) {
		error = -EIO;
		goto finish_locked;
	}
	raw_spin_unlock_irqrestore(&ne->ni_lock, flags);
	do {
		u64 stamp;

		sample.ni_fifo = ni_rd(ne, NI_RX_FIFO_STAT);
		sample.pp_state = readl(ne->fe + FE_DBG_PP);
		sample.pp_count = readl(ne->fe + FE_DBG_PP_CNTR);
		sample.pe_debug = readl(ne->fe + FE_PE_DEBUG);
		sample.qm_status = qm_rd(ne, QM_STATUS_0);
		sample.tm_buffers = readl(ne->tm + TM_BM_STATUS_1);
		sample.tm_global = readl(ne->tm + TM_BM_STATUS_2);
		sample.tm_internal = readl(ne->tm + TM_BM_INT_STATUS_1);
		for (i = 0; i < 4; i++) {
			sample.cpu_free[i] = qm_rd(ne, QM_CPU_PATH_FREE_BUFFERS(i));
			sample.cpu_total[i] = qm_rd(ne, QM_CPU_PATH_BUFFERS(i));
		}
		stamp = ktime_get_ns();
		if (stamp >= deadline || !READ_ONCE(gate.active))
			break;
		if (cs_fe_retire_empty(&sample, pools)) {
			if (!stable || previous != sample.pe_debug) {
				stable = stamp;
			} else if (stamp - stable >= 100 * NSEC_PER_USEC) {
				error = 0;
				break;
			}
		} else {
			stable = 0;
		}
		previous = sample.pe_debug;
		usleep_range(10, 20);
	} while (ktime_get_ns() < deadline);
	raw_spin_lock_irqsave(&ne->ni_lock, flags);
	/* Timeout restoration invalidates the observation, even if counters match. */
	if (!gate.active || ktime_get_ns() >= deadline)
		error = -EAGAIN;
finish_locked:
	if (gate.active)
		cs_ne_retire_restore(&gate);
	if (gate.restore_error)
		error = gate.restore_error;
unlock:
	raw_spin_unlock_irqrestore(&ne->ni_lock, flags);
	hrtimer_cancel(&gate.timer);
	destroy_hrtimer_on_stack(&gate.timer);
	return error;
}

static int cs_ne_live_register(struct platform_device *pdev, struct cs_ne *ne)
{
	struct resource *res;
	unsigned int extent;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "fe");
	if (!res)
		return -EINVAL;

	extent = min_t(resource_size_t, resource_size(res), UINT_MAX);
	ne->fe_live = cs7542_fe_live_create(ne->dev, ne->fe, extent,
					    cs_ne_fe_retire_quiet, ne);
	if (IS_ERR(ne->fe_live))
		return PTR_ERR(ne->fe_live);

	return devm_add_action_or_reset(ne->dev, cs_ne_live_release, ne);
}
#endif

static int cs_ne_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int ports;
	int ret, i, nports = 0;
	struct cs_ne *ne;

	/* An IOMMU domain can be detached on unbind even if the driver
	 * retains the buffers after a failed DMA shutdown.
	 */
	if (device_iommu_mapped(dev))
		return dev_err_probe(dev, -EOPNOTSUPP, "IOMMU not supported\n");

	ne = kzalloc(sizeof(*ne), GFP_KERNEL);
	if (!ne)
		return -ENOMEM;
	/* Removal cannot fail. Keep the recovery code resident until
	 * DMA stops, even if a failed reset leaves mappings pinned.
	 */
	if (!try_module_get(THIS_MODULE)) {
		kfree(ne);
		return -ENODEV;
	}
	ne->dev = dev;
	raw_spin_lock_init(&ne->ni_lock);
	ret = devm_add_action_or_reset(dev, cs_ne_context_release, ne);
	if (ret)
		return ret;
	xa_init(&ne->rx_buffers);
	for (i = 0; i < CS_NE_PORTS; i++) {
		spin_lock_init(&ne->rx_pool[i].lock);
		INIT_LIST_HEAD(&ne->rx_pending[i]);
	}
	spin_lock_init(&ne->rx_lock);
	INIT_DELAYED_WORK(&ne->rx_retry, cs_ne_rx_retry);
	/* Keep all allocated buffers CPU-owned until probe commits. */
	ne->rx_stopping = true;
	ne->txq.ne = ne;
	ne->txq.stopping = true;
	spin_lock_init(&ne->txq.lock);
	INIT_WORK(&ne->txq.orphan_work, cs_ne_tx_orphan_work);
	hrtimer_setup(&ne->txq.timer, cs_ne_tx_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);
	platform_set_drvdata(pdev, ne);

	ne->global = syscon_regmap_lookup_by_phandle(dev->of_node,
						     "cortina,global-syscon");
	if (IS_ERR(ne->global))
		return dev_err_probe(dev, PTR_ERR(ne->global),
				     "global syscon\n");
	ret = cs_ne_check_reserved_memory(ne);
	if (ret)
		return ret;
	ne->ni = cs_ne_iomap(pdev, "ni", 0x500);
	ne->dma = cs_ne_iomap(pdev, "dma", 0x800);
	ne->fe = cs_ne_iomap(pdev, "fe", 0x4000);
	ne->qm = cs_ne_iomap(pdev, "qm", 0x400);
	ne->tm = cs_ne_iomap(pdev, "tm", 0x800);
	ne->sch = cs_ne_iomap(pdev, "sch", 0x100);
	ne->xram = cs_ne_iomap(pdev, "xram", 0x100000);
	if (IS_ERR(ne->ni))
		return dev_err_probe(dev, PTR_ERR(ne->ni), "NI resource\n");
	if (IS_ERR(ne->dma))
		return dev_err_probe(dev, PTR_ERR(ne->dma),
				     "complete LSO/SSP DMA resource\n");
	if (IS_ERR(ne->fe))
		return dev_err_probe(dev, PTR_ERR(ne->fe), "FE resource\n");
	if (IS_ERR(ne->qm))
		return dev_err_probe(dev, PTR_ERR(ne->qm), "QM resource\n");
	if (IS_ERR(ne->tm))
		return dev_err_probe(dev, PTR_ERR(ne->tm), "TM resource\n");
	if (IS_ERR(ne->sch))
		return dev_err_probe(dev, PTR_ERR(ne->sch), "SCH resource\n");
	if (IS_ERR(ne->xram))
		return dev_err_probe(dev, PTR_ERR(ne->xram), "XRAM resource\n");

	for (i = 0; i < CS_NE_NUM_RESETS; i++)
		ne->resets[i].id = cs_ne_reset_names[i];
	ret = devm_reset_control_bulk_get_exclusive(dev, CS_NE_NUM_RESETS,
						    ne->resets);
	if (ret)
		return dev_err_probe(dev, ret, "exclusive engine resets\n");
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = cs_ne_cache_addresses(ne);
	if (ret < 0)
		return ret;
	ports = ret;

#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	ret = cs_ne_live_register(pdev, ne);
	if (ret)
		return ret;
#endif

	/*
	 * ARM firmware must quiesce DMA before handoff, including SSP.
	 * Drain leftover network queues before resetting the shared block.
	 */
	ret = cs_ne_drain(ne);
	if (ret)
		return dev_err_probe(dev, ret,
				     "engine did not drain before reset\n");

	ret = devm_add_action_or_reset(dev, cs_ne_hw_cleanup, ne);
	if (ret)
		return ret;

	ret = cs_ne_assert_resets(ne);
	if (ret)
		return dev_err_probe(dev, ret, "assert engine reset\n");
	/* Reset pulse width, not an inferred DMA idle condition. */
	usleep_range(100, 200);
	cs_ne_reclaim_buffers(dev);
	ret = reset_control_bulk_deassert(CS_NE_NUM_RESETS, ne->resets);
	if (ret)
		return dev_err_probe(dev, ret, "release engine reset\n");
	ret = cs_ne_ni_init(ne, ports);
	if (ret)
		return ret;
	ret = cs_ne_dma_init(ne);
	if (ret)
		return ret;

	ret = cs_ne_qm_init(ne);
	if (ret)
		return ret;
	ret = cs752x_sch_init(dev, ne->sch);
	if (ret)
		return dev_err_probe(dev, ret, "SCH init failed\n");
	ret = cs752x_tm_init(dev, ne->tm);
	if (ret)
		return dev_err_probe(dev, ret, "TM init failed\n");
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	ret = cs7542_fe_live_init(ne->fe_live, cs752x_fe_init);
#else
	ret = cs752x_fe_init(dev, ne->fe);
#endif
	if (ret)
		return dev_err_probe(dev, ret, "FE init failed\n");

	/* phylink_create() and destroy() may acquire RTNL themselves. */
	for_each_available_child_of_node_scoped(dev->of_node, np) {
		if (!of_node_name_eq(np, "ethernet-port"))
			continue;
		ret = cs_ne_probe_port(ne, np);
		if (ret)
			return dev_err_probe(dev, ret,
					     "%pOF: port probe failed\n", np);
		nports++;
	}
	if (!nports)
		return -ENODEV;

#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	for (i = 0; i < CS_NE_PORTS; i++) {
		if (!ne->ports[i])
			continue;
		ret = cs7542_fe_live_bind(ne->fe_live, ne->ports[i]->ndev, i);
		if (ret)
			return ret;
	}
#endif
	/* Prepare all shared pools before any netdev can open. */
	rtnl_lock();
	for (i = 0; i < CS_NE_PORTS; i++) {
		if (!ne->ports[i])
			continue;
		ret = register_netdevice(ne->ports[i]->ndev);
		if (ret) {
			/* A notifier may have queued this port for unregister. */
			cs_ne_port_quiesce(ne->ports[i]);
			goto unlock;
		}
		ne->ports[i]->registered = true;
	}

	/* Revoke hardware ownership before releasing any mappings. */
	ne->hw_active = true;
#ifdef CONFIG_CS7542_FE_LIVE_OWNER
	cs7542_fe_live_activate(ne->fe_live);
#endif
	/* Probe cannot fail once DMA addresses have been published. */
	spin_lock_bh(&ne->rx_lock);
	ne->rx_stopping = false;
	spin_unlock_bh(&ne->rx_lock);
	cs_ne_rx_kick(ne);
	writel(DMA_ENABLE | FIELD_PREP(DMA_BURST_LEN, 3),
	       ne->dma + DMA_LSO_TXDMA_CONTROL);
	writel(1, ne->dma + DMA_LSO_TXQ_CONTROL(0));
	ret = 0;
unlock:
	rtnl_unlock();
	return ret;
}

static const struct of_device_id cs_ne_of_match[] = {
	{ .compatible = "cortina,cs7542-ethernet" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs_ne_of_match);

static int cs_ne_pm_prepare(struct device *dev)
{
	struct cs_ne *ne = dev_get_drvdata(dev);

	/*
	 * Even with all ports down, the shared DMA engine owns RX pages.
	 * Refuse system sleep until we can stop it and restore the pools.
	 */
	if (ne && ne->hw_active) {
		dev_err(dev, "cannot suspend with network DMA active\n");
		return -EBUSY;
	}

	return 0;
}

static const struct dev_pm_ops cs_ne_pm_ops = {
	.prepare = cs_ne_pm_prepare,
};

static struct platform_driver cs_ne_driver = {
	.probe = cs_ne_probe,
	.remove = cs_ne_remove,
	.shutdown = cs_ne_shutdown,
	.driver = {
		.name = "cs7542-ethernet",
		.of_match_table = cs_ne_of_match,
		.pm = pm_sleep_ptr(&cs_ne_pm_ops),
	},
};
module_platform_driver(cs_ne_driver);

MODULE_AUTHOR("Fil Dunsky <filipp.dunsky@gmail.com>");
MODULE_DESCRIPTION("Cortina CS7542 network engine driver");
MODULE_LICENSE("GPL");
