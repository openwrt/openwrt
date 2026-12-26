// SPDX-License-Identifier: GPL-2.0-only
/*
 * Broadcom BCA SYSTEMPORT v2 Ethernet driver
 *
 * SYSTEMPORT v2 is used in several BCA SoCs (BCM47622 / BCM6755, BCM63178,
 * BCM6756), each with small register differences. It is a different
 * register layout than the STB SYSTEMPORT of bcmsysport.c. Only the
 * BCM47622 is supported so far.
 *
 * The BCM47622 has two SYSTEMPORT v2 instances, each with its own UniMAC.
 * A shared "misc" block controls the internal GPHY, the RGMII interface and
 * the crossbar that routes the GPHY or RGMII port to a SYSTEMPORT, and it
 * hosts the MDIO controller.
 *
 * Register layout and init/stop sequences follow the Broadcom BCA U-Boot
 * driver (bcmbca_sysport_v2.c, bcm_ethsw_phy.c, brcm_rgmii.c). This driver
 * uses RDMA ring 0 with descriptors in DDR and four TDMA queues fed through
 * their descriptor write ports. The RDMA can only select a ring by MAC address
 * or Broadcom tag, so there is no RSS.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/hash.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/skbuff.h>
#include <linux/u64_stats_sync.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/netdev_queues.h>
#include <net/page_pool/helpers.h>

#include "unimac.h"

/* Shared misc block */
#define MISC_XBAR_CNTRL			0x04
#define  MISC_XBAR_SYSPORT_RGMII(i)	BIT(i)
#define MISC_RGMII_CNTRL		0x20
#define  RGMII_MODE_EN			BIT(0)
#define  RGMII_ID_MODE_DIS		BIT(1)
#define  RGMII_PORT_MODE		GENMASK(4, 2)
#define  RGMII_PORT_MODE_RGMII		3
#define MISC_RGMII_IB_STATUS		0x24
#define  IB_STATUS_SPEED_100		BIT(0)
#define  IB_STATUS_SPEED_1000		BIT(1)
#define  IB_STATUS_DUPLEX		BIT(2)
#define  IB_STATUS_LINK			BIT(3)
#define  IB_STATUS_OVRD			BIT(4)
#define MISC_RGMII_RX_CLOCK_DELAY	0x28
#define  RX_CLOCK_DELAY_ON		0xc8
#define  RX_CLOCK_DELAY_BYPASS		0xf8	/* IDDQ | BYPASS */
#define MISC_SPHY_TEST_CNTRL		0xbc
#define MISC_SPHY_CNTRL			0xc0
#define  SPHY_IDDQ_BIAS			BIT(0)
#define  SPHY_EXT_PWR_DOWN		BIT(1)
#define  SPHY_IDDQ_GLOBAL_PWR		BIT(3)
#define  SPHY_RESET			BIT(5)
#define  SPHY_PHYAD			GENMASK(12, 8)
#define MISC_MDIO_CFG			0x304
#define  MDIO_CFG_C22			BIT(0)
#define  MDIO_CFG_FREE_RUN_CLK		BIT(13)

/* GPHY power-up workaround delay (phy_wkard_timeout in the vendor DT) */
#define GPHY_WKARD_DELAY_MS		25

/* SYSTEMPORT blocks */
#define SP_TOPCTRL			0x0000
#define  TOPCTRL_REV			(SP_TOPCTRL + 0x00)
#define  TOPCTRL_RX_FLUSH		(SP_TOPCTRL + 0x04)
#define  TOPCTRL_TX_FLUSH		(SP_TOPCTRL + 0x08)

#define SP_RXCHK			0x0300
#define  RXCHK_CONTROL			(SP_RXCHK + 0x00)
#define   RXCHK_EN			BIT(0)
#define   RXCHK_IPV6_DUP_EXTHDR_EN	BIT(16)
#define   RXCHK_PARSE_AUTH		BIT(23)
#define   RXCHK_USE_IPV4DATALEN		BIT(24)
#define   RXCHK_USE_IPV6DATALEN		BIT(25)

#define SP_RBUF				0x0400
#define  RBUF_CONTROL			(SP_RBUF + 0x00)
#define   RBUF_RSB_MODE			GENMASK(1, 0)
#define   RBUF_RSB_MODE_RSB32		2
#define   RBUF_4B_ALIGN			BIT(2)
#define   RBUF_BTAG_STRIP		BIT(3)
#define   RBUF_BAD_PKT_DISCARD		BIT(4)
#define  RBUF_PKT_READY_THRESH		(SP_RBUF + 0x04)
#define  RBUF_OVFL_DISC_CNTR		(SP_RBUF + 0x0c)
#define  RBUF_ERR_PKT_CNTR		(SP_RBUF + 0x10)

#define SP_UMAC				0x0800
/* 47622 specific UMAC_CMD bits, set by the vendor flow control code */
#define  CMD_SW_OVERRIDE_TX		BIT(17)
#define  CMD_SW_OVERRIDE_RX		BIT(18)

/* UniMAC MIB counters */
#define SP_MIB				0x0c00
#define  MIB_GR64			0x000
#define  MIB_GR2047			0x01c
#define  MIB_GRMCA			0x030
#define  MIB_GRBCA			0x034
#define  MIB_GRFCS			0x038
#define  MIB_GRXCF			0x03c
#define  MIB_GRXPF			0x040
#define  MIB_GRXUO			0x044
#define  MIB_GRALN			0x048
#define  MIB_GROVR			0x058
#define  MIB_GRJBR			0x05c
#define  MIB_GRPOK			0x064
#define  MIB_TR64			0x080
#define  MIB_TR2047			0x09c
#define  MIB_GTMCA			0x0ac
#define  MIB_GTBCA			0x0b0
#define  MIB_GTXPF			0x0b4
#define  MIB_GTXCF			0x0b8
#define  MIB_GTDRF			0x0c4
#define  MIB_GTEDF			0x0c8
#define  MIB_GTSCL			0x0cc
#define  MIB_GTMCL			0x0d0
#define  MIB_GTLCL			0x0d4
#define  MIB_GTXCL			0x0d8
#define  MIB_GTPOK			0x0ec
#define  MIB_RRUND			0x104
#define  MIB_RRFRG			0x108

#define SP_RDMA				0x2000
#define  RDMA_CONTROL			(SP_RDMA + 0x1080)
#define   RDMA_EN			BIT(0)
#define   RDMA_RING_CFG			GENMASK(2, 1)
#define   RDMA_RING_CFG_DDR		1
#define   RDMA_DDR_DESC_WR_EN		BIT(15)
#define  RDMA_STATUS			(SP_RDMA + 0x1084)
#define   RDMA_STATUS_DISABLED		BIT(0)
#define   RDMA_STATUS_DESC_RAM_BUSY	BIT(1)
#define  RDMA_LOCRAM_DESCRING_SIZE(r)	(SP_RDMA + 0x10b0 + (r) * 4)
#define   RDMA_RING_EN			BIT(17)
#define  RDMA_PKTBUF_SIZE(r)		(SP_RDMA + 0x10d0 + (r) * 4)
#define  RDMA_PINDEX(r)			(SP_RDMA + 0x10f0 + (r) * 4)
#define  RDMA_CINDEX(r)			(SP_RDMA + 0x1110 + (r) * 4)
#define   RDMA_INDEX			GENMASK(15, 0)
#define   RDMA_PINDEX_DISCARDS		GENMASK(31, 16)
#define  RDMA_BUFDONE_INTR_CFG(r)	(SP_RDMA + 0x1130 + (r) * 4)
#define   DMA_INTR_FRAMES		GENMASK(8, 0)
#define   DMA_INTR_USECS		GENMASK(31, 16)
#define  RDMA_DDR_DESC_RING_START(i)	(SP_RDMA + 0x1170 + (i) * 4)
#define  RDMA_DDR_DESC_RING_SIZE(r)	(SP_RDMA + 0x11b0 + (r) * 4)

#define SP_TDMA				0x4000
#define  TDMA_WRITE_PORT_LO(q)		(SP_TDMA + (q) * 8)
#define  TDMA_WRITE_PORT_HI(q)		(SP_TDMA + (q) * 8 + 4)
#define  TDMA_DESC_RING_CONTROL(q)	(SP_TDMA + 0x200 + (q) * 4)
#define   TDMA_RING_EN			BIT(1)
#define  TDMA_MAX_THRESHOLD(q)		(SP_TDMA + 0x380 + (q) * 4)
#define   TDMA_MAX_THRESHOLD_MAX	GENMASK(8, 0)
#define   TDMA_MAX_THRESHOLD_HYST	GENMASK(24, 16)
#define  TDMA_INTR_CONTROL(q)		(SP_TDMA + 0x400 + (q) * 4)
#define  TDMA_PROD_CONS(q)		(SP_TDMA + 0x480 + (q) * 4)
#define   TDMA_PROD			GENMASK(15, 0)
#define   TDMA_CONS			GENMASK(31, 16)
#define  TDMA_MAPPING(q)		(SP_TDMA + 0x500 + (q) * 4)
#define   TDMA_MAP_IGNORE_STATUS	BIT(6)
#define  TDMA_DDR_DESC_RING_START(i)	(SP_TDMA + 0x600 + (i) * 4)
#define  TDMA_DDR_DESC_RING_SIZE(q)	(SP_TDMA + 0x700 + (q) * 4)
#define  TDMA_DDR_DESC_RING_PUSH_TIMER(q) (SP_TDMA + 0x800 + (q) * 4)
#define  TDMA_CONTROL			(SP_TDMA + 0x884)
#define   TDMA_EN			BIT(0)
#define   TDMA_TSB_EN			BIT(1)
#define   TDMA_RING_CFG			BIT(19)
#define   TDMA_ACB_EN			BIT(27)
#define  TDMA_STATUS			(SP_TDMA + 0x888)
#define   TDMA_STATUS_DISABLED		BIT(0)
#define   TDMA_STATUS_LL_RAM_INIT_BUSY	BIT(1)
#define  TDMA_TIER1_ARB_CTRL		(SP_TDMA + 0x890)
#define  TDMA_TIER1_ARB_QUEUE_EN	(SP_TDMA + 0x8b0)
#define  TDMA_TIER2_ARB_CTRL		(SP_TDMA + 0x8d0)

/* INTRL2[k] / INTC[k] drive interrupt line k of the SYSTEMPORT */
#define SP_NUM_INTRL2			(SP_IRQ_TX + SP_NUM_TXQ)
#define SP_INTRL2(k)			(0x8200 + (k) * 0x20)
#define  INTRL2_CLEAR			0x08
#define  INTRL2_MASK_SET		0x10
#define  INTRL2_MASK_CLEAR		0x14
#define SP_INTC(k)			(0x8300 + (k) * 0x20)
#define  INTC_MAPPING_1			0x00
#define  INTC_MAPPING_0			0x04
#define  INTC_PSB_EN			0x08
#define  INTC_CSB_EN			0x0c
#define  INTC_MAP_TDMA			0
#define  INTC_MAP_RDMA			1

#define SP_IRQ_RX			0
#define SP_IRQ_TX			1
#define SP_NUM_TXQ			4

/* DMA descriptor word 1, status bits as in the upstream bcmsysport.h */
#define DESC_ADDR_HI			GENMASK(7, 0)
#define DESC_TX_APPEND_CRC		BIT(11)
#define DESC_RX_ERR			BIT(12)
#define DESC_RX_OVERFLOW		BIT(13)
#define DESC_RX_L4_CSUM_OK		BIT(15)
#define DESC_TX_L4_CSUM			BIT(15)
#define DESC_SOP			BIT(16)
#define DESC_EOP			BIT(17)
#define DESC_LEN			GENMASK(31, 18)

/* Receive status block (RSB32) in front of each frame */
struct bcmbca_sp_rsb {
	__le32 status;		/* as in the second word of a descriptor */
	__le32 brcm_tag;
	__le32 l3;
	__le32 info;
	__le32 l4;
	__le32 ip_dst;
	__le32 ip_src;
	__le32 ports;
};

#define RSB_INFO_HASH			GENMASK(15, 0)
#define RSB_INFO_FRAGMENT		BIT(17)
#define RSB_INFO_UDP			BIT(22)
#define RSB_INFO_TCP			BIT(23)

/* Transmit status block in front of each frame */
#define TSB_LEN				8
#define TSB_CSUM_OFFSET			GENMASK(8, 0)
#define TSB_CSUM_START			GENMASK(17, 9)
#define TSB_CSUM_UDP			BIT(18)
#define TSB_CSUM_LENGTH_VALID		BIT(19)

#define SP_RX_RING_SIZE			512
#define SP_RX_RING_BYTES	(SP_RX_RING_SIZE * 2 * sizeof(u32))
#define SP_RX_LOCRAM_SIZE		128
#define SP_RX_BUF_SIZE			2048
#define SP_RX_BUF_OFFSET		NET_SKB_PAD
/* RBUF_4B_ALIGN puts 2 bytes in front of each frame, so the IP header is aligned */
#define SP_RX_PREFIX_LEN		(sizeof(struct bcmbca_sp_rsb) + 2)
/* The status block, and the frame's headers as far as they fit */
#define SP_RX_HEAD_LEN		L1_CACHE_ALIGN(sizeof(struct bcmbca_sp_rsb))
#define SP_TX_RING_SIZE			128
#define SP_TX_STOP_THRESH		(MAX_SKB_FRAGS + 1)
#define SP_TX_WAKE_THRESH		(2 * SP_TX_STOP_THRESH)
/* Without FCS, has to fit one buffer */
#define SP_MAX_FRAME_LEN		2004

#define SP_RX_FRAMES			16
#define SP_RX_USECS			20
#define SP_TX_FRAMES			16
#define SP_TX_USECS			50

struct bcm47622_misc {
	void __iomem *base;
};

struct bcmbca_sp_tx_slot {
	struct sk_buff *skb;	/* only for the last descriptor of a frame */
	dma_addr_t dma;
	unsigned int len;
	bool head;		/* skb->data, mapped with dma_map_single() */
};

struct bcmbca_sp_txq {
	struct bcmbca_sp *priv;
	struct napi_struct napi;
	unsigned int id;
	int irq;

	struct bcmbca_sp_tx_slot slots[SP_TX_RING_SIZE];
	u16 prod ____cacheline_aligned_in_smp;
	u16 cons ____cacheline_aligned_in_smp;
};

struct bcmbca_sp {
	struct device *dev;
	struct net_device *ndev;
	void __iomem *base;
	struct bcm47622_misc *misc;

	struct phylink *phylink;
	struct phylink_config phylink_config;

	struct napi_struct rx_napi;
	int rx_irq;
	bool up;
	bool dma_stuck;
	struct delayed_work reset_work;
	spinlock_t umac_lock;	/* protects UMAC_CMD */
	spinlock_t desc_lock;	/* protects the TDMA write ports */

	struct page_pool *page_pool;
	struct page *rx_pages[SP_RX_RING_SIZE];
	__le32 *rx_ring;
	dma_addr_t rx_ring_dma;
	u16 rx_cons;
	u16 rx_discards;

	struct bcmbca_sp_txq txqs[SP_NUM_TXQ];

	u32 rx_frames;
	u32 rx_usecs;
	u32 tx_frames;
	u32 tx_usecs;
};

/*
 * Misc block
 */

/* The PHY driver resets the GPHY and sets up its AFE */
static void bcm47622_misc_gphy_init(struct bcm47622_misc *misc, u32 addr)
{
	void __iomem *ctrl = misc->base + MISC_SPHY_CNTRL;
	void __iomem *test = misc->base + MISC_SPHY_TEST_CNTRL;
	u32 val;

	/* Power-on workaround */
	writel(readl(ctrl) | SPHY_RESET, ctrl);
	msleep(GPHY_WKARD_DELAY_MS);
	writel(1, test);
	writel(readl(ctrl) & ~(SPHY_IDDQ_BIAS | SPHY_IDDQ_GLOBAL_PWR), ctrl);
	msleep(GPHY_WKARD_DELAY_MS);
	writel(readl(ctrl) | SPHY_IDDQ_BIAS | SPHY_IDDQ_GLOBAL_PWR, ctrl);
	msleep(GPHY_WKARD_DELAY_MS);
	writel(readl(ctrl) & ~SPHY_RESET, ctrl);
	msleep(GPHY_WKARD_DELAY_MS);
	writel(0, test);

	/* Power up */
	val = readl(ctrl);
	val &= ~(SPHY_IDDQ_BIAS | SPHY_EXT_PWR_DOWN | SPHY_PHYAD);
	val |= SPHY_RESET | FIELD_PREP(SPHY_PHYAD, addr);
	writel(val, ctrl);
	udelay(1);
	val &= ~SPHY_IDDQ_GLOBAL_PWR;
	writel(val, ctrl);
	usleep_range(1000, 2000);
	val &= ~SPHY_RESET;
	writel(val, ctrl);
	usleep_range(1000, 2000);
}

static void bcm47622_misc_rgmii_init(struct bcm47622_misc *misc, u32 sysport,
				     bool tx_delay, bool rx_delay)
{
	u32 val;

	val = readl(misc->base + MISC_XBAR_CNTRL);
	val &= ~(MISC_XBAR_SYSPORT_RGMII(0) | MISC_XBAR_SYSPORT_RGMII(1));
	val |= MISC_XBAR_SYSPORT_RGMII(sysport);
	writel(val, misc->base + MISC_XBAR_CNTRL);

	val = readl(misc->base + MISC_RGMII_CNTRL);
	val |= RGMII_MODE_EN;
	FIELD_MODIFY(RGMII_PORT_MODE, &val, RGMII_PORT_MODE_RGMII);
	FIELD_MODIFY(RGMII_ID_MODE_DIS, &val, !tx_delay);
	writel(val, misc->base + MISC_RGMII_CNTRL);

	writel(rx_delay ? RX_CLOCK_DELAY_ON : RX_CLOCK_DELAY_BYPASS,
	       misc->base + MISC_RGMII_RX_CLOCK_DELAY);
}

/* Returns the MDIO address of the GPHY, or -ENODEV if it is not used */
static int bcm47622_misc_gphy_addr(struct device *dev)
{
	struct device_node *mdio __free(device_node) =
		of_get_child_by_name(dev->of_node, "mdio");

	for_each_available_child_of_node_scoped(mdio, phy)
		if (of_property_read_bool(phy, "phy-is-integrated"))
			return of_mdio_parse_addr(dev, phy);

	return -ENODEV;
}

static int bcm47622_misc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bcm47622_misc *misc;
	int addr, err;
	u32 val;

	misc = devm_kzalloc(dev, sizeof(*misc), GFP_KERNEL);
	if (!misc)
		return -ENOMEM;

	misc->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(misc->base))
		return PTR_ERR(misc->base);

	/*
	 * Clause 22 mode is needed by the internal GPHY and by
	 * mdio-bcm-unimac, which never sets it.
	 */
	val = readl(misc->base + MISC_MDIO_CFG);
	val |= MDIO_CFG_C22 | MDIO_CFG_FREE_RUN_CLK;
	writel(val, misc->base + MISC_MDIO_CFG);

	addr = bcm47622_misc_gphy_addr(dev);
	if (addr >= 0)
		bcm47622_misc_gphy_init(misc, addr);
	else if (addr != -ENODEV)
		return addr;

	/* Probe the MDIO controller only once the GPHY is powered */
	err = devm_of_platform_populate(dev);
	if (err)
		return dev_err_probe(dev, err, "failed to populate children\n");

	/* The SYSTEMPORT driver waits for this */
	platform_set_drvdata(pdev, misc);

	return 0;
}

static const struct of_device_id bcm47622_misc_of_match[] = {
	{ .compatible = "brcm,bcm6755-systemport-misc" },
	{}
};
MODULE_DEVICE_TABLE(of, bcm47622_misc_of_match);

static struct platform_driver bcm47622_misc_driver = {
	.driver = {
		.name = "bcm47622-systemport-misc",
		.of_match_table = bcm47622_misc_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = bcm47622_misc_probe,
};

/*
 * SYSTEMPORT
 */

static u32 sp_read(struct bcmbca_sp *priv, u32 offset)
{
	return readl(priv->base + offset);
}

static void sp_write(struct bcmbca_sp *priv, u32 offset, u32 val)
{
	writel(val, priv->base + offset);
}

static void sp_maskset(struct bcmbca_sp *priv, u32 offset, u32 mask, u32 set)
{
	sp_write(priv, offset, (sp_read(priv, offset) & ~mask) | set);
}

static int bcmbca_sp_wait(struct bcmbca_sp *priv, u32 offset, u32 mask,
			  u32 set)
{
	u32 val;
	int err;

	err = readl_poll_timeout(priv->base + offset, val, (val & mask) == set,
				 10, 100000);
	if (err)
		dev_err(priv->dev, "register %04x stays at %08x\n", offset, val);

	return err;
}

/* The only address filter of the UniMAC is its own address */
static u32 bcmbca_sp_umac_promisc(struct bcmbca_sp *priv)
{
	return priv->ndev->flags & IFF_PROMISC ? CMD_PROMISC : 0;
}

static void bcmbca_sp_umac_cmd_maskset(struct bcmbca_sp *priv, u32 mask,
				       u32 set)
{
	spin_lock_bh(&priv->umac_lock);
	sp_maskset(priv, SP_UMAC + UMAC_CMD, mask, set);
	spin_unlock_bh(&priv->umac_lock);
}

static void bcmbca_sp_set_umac_addr(struct bcmbca_sp *priv)
{
	const u8 *addr = priv->ndev->dev_addr;

	sp_write(priv, SP_UMAC + UMAC_MAC0, get_unaligned_be32(addr));
	sp_write(priv, SP_UMAC + UMAC_MAC1, get_unaligned_be16(addr + 4));
}

/*
 * Disables the MAC. In this state it takes and drops what the TDMA sends: the
 * reset ends a pause, and at 1000 Mbps it needs no clock from the PHY.
 */
static void bcmbca_sp_umac_init(struct bcmbca_sp *priv)
{
	bcmbca_sp_umac_cmd_maskset(priv, ~0U, CMD_SW_RESET |
				   CMD_SPEED_1000 << CMD_SPEED_SHIFT |
				   CMD_CNTL_FRM_EN | CMD_NO_LEN_CHK |
				   CMD_SW_OVERRIDE_TX | CMD_SW_OVERRIDE_RX);
	fsleep(10);

	/* Longer frames are cut to this length, and dropped by the RX path */
	sp_write(priv, SP_UMAC + UMAC_MAX_FRAME_LEN, SP_MAX_FRAME_LEN + 1);
	bcmbca_sp_set_umac_addr(priv);

	bcmbca_sp_umac_cmd_maskset(priv, CMD_SW_RESET | CMD_PROMISC,
				   bcmbca_sp_umac_promisc(priv));
}

static void bcmbca_sp_rx_desc_set(struct bcmbca_sp *priv, unsigned int idx)
{
	dma_addr_t dma = page_pool_get_dma_addr(priv->rx_pages[idx]) +
			 SP_RX_BUF_OFFSET;

	/* The RDMA only looks at it once RDMA_CINDEX is updated */
	priv->rx_ring[2 * idx] = cpu_to_le32(lower_32_bits(dma));
	priv->rx_ring[2 * idx + 1] =
		cpu_to_le32(FIELD_PREP(DESC_LEN, SP_RX_BUF_SIZE) |
			    FIELD_PREP(DESC_ADDR_HI, upper_32_bits(dma)));
}

static void bcmbca_sp_set_coalesce_regs(struct bcmbca_sp *priv)
{
	unsigned int q;

	sp_write(priv, RDMA_BUFDONE_INTR_CFG(0),
		 FIELD_PREP(DMA_INTR_FRAMES, priv->rx_frames) |
		 FIELD_PREP(DMA_INTR_USECS, priv->rx_usecs));

	for (q = 0; q < SP_NUM_TXQ; q++)
		sp_write(priv, TDMA_INTR_CONTROL(q),
			 FIELD_PREP(DMA_INTR_FRAMES, priv->tx_frames) |
			 FIELD_PREP(DMA_INTR_USECS, priv->tx_usecs));
}

static void bcmbca_sp_dma_init(struct bcmbca_sp *priv)
{
	unsigned int i, q;

	/* RBUF: status block, IP alignment, keep tags, drop bad frames */
	sp_maskset(priv, RBUF_CONTROL, RBUF_RSB_MODE | RBUF_BTAG_STRIP,
		   FIELD_PREP(RBUF_RSB_MODE, RBUF_RSB_MODE_RSB32) |
		   RBUF_4B_ALIGN | RBUF_BAD_PKT_DISCARD);
	sp_write(priv, RBUF_PKT_READY_THRESH, 0x80);
	/*
	 * Unlike the reset value this keeps frames with unknown LLC or PPPoE
	 * headers, and leaves tunnels alone, whose inner length is not checked.
	 */
	sp_write(priv, RXCHK_CONTROL,
		 RXCHK_EN | RXCHK_IPV6_DUP_EXTHDR_EN | RXCHK_PARSE_AUTH |
		 RXCHK_USE_IPV4DATALEN | RXCHK_USE_IPV6DATALEN);

	/* RDMA ring 0, descriptors in DDR */
	sp_maskset(priv, RDMA_CONTROL, RDMA_RING_CFG | RDMA_DDR_DESC_WR_EN,
		   FIELD_PREP(RDMA_RING_CFG, RDMA_RING_CFG_DDR));
	sp_write(priv, RDMA_LOCRAM_DESCRING_SIZE(0),
		 RDMA_RING_EN | SP_RX_LOCRAM_SIZE);
	sp_write(priv, RDMA_PKTBUF_SIZE(0), ilog2(SP_RX_BUF_SIZE));
	sp_write(priv, RDMA_CINDEX(0), 0);
	sp_write(priv, RDMA_PINDEX(0), 0);
	sp_write(priv, RDMA_DDR_DESC_RING_START(0),
		 lower_32_bits(priv->rx_ring_dma));
	sp_write(priv, RDMA_DDR_DESC_RING_START(1),
		 upper_32_bits(priv->rx_ring_dma));
	for (i = 0; i < SP_RX_RING_SIZE; i++)
		bcmbca_sp_rx_desc_set(priv, i);
	sp_write(priv, RDMA_DDR_DESC_RING_SIZE(0), ilog2(SP_RX_RING_SIZE));
	priv->rx_cons = 0;
	priv->rx_discards = FIELD_GET(RDMA_PINDEX_DISCARDS,
				      sp_read(priv, RDMA_PINDEX(0)));

	/* TDMA queues, fed through their descriptor write ports */
	for (q = 0; q < SP_NUM_TXQ; q++) {
		sp_write(priv, TDMA_DESC_RING_CONTROL(q), TDMA_RING_EN);
		sp_write(priv, TDMA_PROD_CONS(q), 0);
		sp_write(priv, TDMA_DDR_DESC_RING_START(2 * q), 0);
		sp_write(priv, TDMA_DDR_DESC_RING_START(2 * q + 1), 0);
		sp_write(priv, TDMA_MAPPING(q), TDMA_MAP_IGNORE_STATUS);
		sp_write(priv, TDMA_DDR_DESC_RING_PUSH_TIMER(q), 1);
		sp_write(priv, TDMA_DDR_DESC_RING_SIZE(q), 0);
		sp_write(priv, TDMA_MAX_THRESHOLD(q),
			 FIELD_PREP(TDMA_MAX_THRESHOLD_MAX, SP_TX_RING_SIZE) |
			 FIELD_PREP(TDMA_MAX_THRESHOLD_HYST, 1));
		priv->txqs[q].prod = 0;
		priv->txqs[q].cons = 0;
	}

	bcmbca_sp_set_coalesce_regs(priv);

	/* Round robin, all queues are in the first group */
	sp_write(priv, TDMA_TIER2_ARB_CTRL, 1);
	sp_write(priv, TDMA_TIER1_ARB_CTRL, 1);
	sp_write(priv, TDMA_TIER1_ARB_QUEUE_EN, GENMASK(SP_NUM_TXQ - 1, 0));

	sp_maskset(priv, TDMA_CONTROL, TDMA_RING_CFG | TDMA_ACB_EN,
		   TDMA_TSB_EN);
}

static int bcmbca_sp_dma_enable(struct bcmbca_sp *priv)
{
	int err;

	sp_maskset(priv, RDMA_CONTROL, 0, RDMA_EN);
	err = bcmbca_sp_wait(priv, RDMA_STATUS, RDMA_STATUS_DISABLED |
			     RDMA_STATUS_DESC_RAM_BUSY, 0);
	if (err)
		return err;

	sp_maskset(priv, TDMA_CONTROL, 0, TDMA_EN);
	return bcmbca_sp_wait(priv, TDMA_STATUS, TDMA_STATUS_DISABLED |
			      TDMA_STATUS_LL_RAM_INIT_BUSY, 0);
}

/*
 * Returns an error if a DMA engine could not be confirmed stopped. Never flush
 * before that: with frames in flight it blocks the DMA of both directions until
 * the next reset of the SoC.
 */
static int bcmbca_sp_hw_stop(struct bcmbca_sp *priv)
{
	unsigned int q;
	u32 val;
	int err;

	bcmbca_sp_umac_init(priv);

	/* RX: let a pending DMA complete, stop the DMA */
	fsleep(1000);
	sp_maskset(priv, RDMA_CONTROL, RDMA_EN, 0);
	err = bcmbca_sp_wait(priv, RDMA_STATUS, RDMA_STATUS_DISABLED,
			     RDMA_STATUS_DISABLED);
	if (err)
		return err;

	/* TX: the MAC takes the frames that are still queued */
	for (q = 0; q < SP_NUM_TXQ; q++) {
		err = readl_poll_timeout(priv->base + TDMA_PROD_CONS(q),
					 val, FIELD_GET(TDMA_PROD, val) ==
					 FIELD_GET(TDMA_CONS, val), 10, 100000);
		if (err) {
			dev_err(priv->dev, "TDMA queue %u did not drain (%08x)\n",
				q, val);
			return err;
		}
	}
	sp_maskset(priv, TDMA_CONTROL, TDMA_EN, 0);
	err = bcmbca_sp_wait(priv, TDMA_STATUS, TDMA_STATUS_DISABLED,
			     TDMA_STATUS_DISABLED);
	if (err)
		return err;

	/* Disable the rings, dma_init sets them up again */
	sp_maskset(priv, RDMA_CONTROL, RDMA_RING_CFG, 0);
	sp_write(priv, TOPCTRL_RX_FLUSH, 1);
	sp_write(priv, TOPCTRL_TX_FLUSH, 1);
	fsleep(100);
	sp_maskset(priv, RDMA_LOCRAM_DESCRING_SIZE(0), RDMA_RING_EN, 0);
	for (q = 0; q < SP_NUM_TXQ; q++)
		sp_maskset(priv, TDMA_DESC_RING_CONTROL(q), TDMA_RING_EN, 0);
	sp_write(priv, TOPCTRL_RX_FLUSH, 0);
	sp_write(priv, TOPCTRL_TX_FLUSH, 0);

	return 0;
}

static void bcmbca_sp_irq_mask_all(struct bcmbca_sp *priv)
{
	unsigned int k;

	for (k = 0; k < SP_NUM_INTRL2; k++) {
		sp_write(priv, SP_INTRL2(k) + INTRL2_MASK_SET, ~0U);
		sp_write(priv, SP_INTRL2(k) + INTRL2_CLEAR, ~0U);
	}
}

static void bcmbca_sp_rx_irq_unmask(struct bcmbca_sp *priv)
{
	sp_write(priv, SP_INTRL2(SP_IRQ_RX) + INTRL2_MASK_CLEAR, BIT(0));
}

static void bcmbca_sp_tx_irq_unmask(struct bcmbca_sp_txq *txq)
{
	sp_write(txq->priv, SP_INTRL2(SP_IRQ_TX + txq->id) + INTRL2_MASK_CLEAR,
		 BIT(txq->id));
}

static void bcmbca_sp_irq_enable(struct bcmbca_sp *priv)
{
	unsigned int k, q;

	/*
	 * INTC[k] selects, for each bit of INTRL2[k], which DMA event of the
	 * ring/queue with the same index it reports. Route RDMA ring 0 to
	 * the RX line and each TDMA queue to a line of its own.
	 */
	for (k = 0; k < SP_NUM_INTRL2; k++) {
		u32 map = k == SP_IRQ_RX ? INTC_MAP_RDMA : INTC_MAP_TDMA;

		sp_write(priv, SP_INTC(k) + INTC_MAPPING_0, map);
		sp_write(priv, SP_INTC(k) + INTC_MAPPING_1, map);
		sp_write(priv, SP_INTC(k) + INTC_PSB_EN, 0);
		sp_write(priv, SP_INTC(k) + INTC_CSB_EN, 0);
		sp_write(priv, SP_INTRL2(k) + INTRL2_CLEAR, ~0U);
	}

	bcmbca_sp_rx_irq_unmask(priv);
	for (q = 0; q < SP_NUM_TXQ; q++)
		bcmbca_sp_tx_irq_unmask(&priv->txqs[q]);
}

static irqreturn_t bcmbca_sp_rx_isr(int irq, void *dev_id)
{
	struct bcmbca_sp *priv = dev_id;

	sp_write(priv, SP_INTRL2(SP_IRQ_RX) + INTRL2_MASK_SET, BIT(0));
	napi_schedule(&priv->rx_napi);

	return IRQ_HANDLED;
}

static irqreturn_t bcmbca_sp_tx_isr(int irq, void *dev_id)
{
	struct bcmbca_sp_txq *txq = dev_id;

	sp_write(txq->priv, SP_INTRL2(SP_IRQ_TX + txq->id) + INTRL2_MASK_SET,
		 BIT(txq->id));
	napi_schedule(&txq->napi);

	return IRQ_HANDLED;
}

static void bcmbca_sp_rx_free(struct bcmbca_sp *priv)
{
	unsigned int i;

	if (priv->dma_stuck) {
		page_pool_disable_direct_recycling(priv->page_pool);
		return;
	}

	for (i = 0; i < SP_RX_RING_SIZE && priv->rx_pages[i]; i++) {
		page_pool_put_full_page(priv->page_pool, priv->rx_pages[i], false);
		priv->rx_pages[i] = NULL;
	}

	page_pool_destroy(priv->page_pool);
}

static int bcmbca_sp_rx_alloc(struct bcmbca_sp *priv)
{
	struct page_pool_params pp = {
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.pool_size = SP_RX_RING_SIZE,
		.nid = NUMA_NO_NODE,
		.dev = priv->dev,
		.netdev = priv->ndev,
		.napi = &priv->rx_napi,
		.dma_dir = DMA_FROM_DEVICE,
		.offset = SP_RX_BUF_OFFSET,
		.max_len = SP_RX_BUF_SIZE,
	};
	unsigned int i;

	priv->page_pool = page_pool_create(&pp);
	if (IS_ERR(priv->page_pool))
		return PTR_ERR(priv->page_pool);

	for (i = 0; i < SP_RX_RING_SIZE; i++) {
		priv->rx_pages[i] = page_pool_alloc_pages(priv->page_pool,
							  GFP_KERNEL);
		if (!priv->rx_pages[i]) {
			bcmbca_sp_rx_free(priv);
			return -ENOMEM;
		}
	}

	return 0;
}

static bool bcmbca_sp_rx_frame_ok(struct bcmbca_sp *priv, u32 status,
				  unsigned int len)
{
	struct net_device *ndev = priv->ndev;

	/* Frames never span buffers as SP_MAX_FRAME_LEN < SP_RX_BUF_SIZE */
	if ((status & (DESC_SOP | DESC_EOP)) != (DESC_SOP | DESC_EOP) ||
	    len < SP_RX_PREFIX_LEN + ETH_HLEN ||
	    len > SP_RX_PREFIX_LEN + SP_MAX_FRAME_LEN)
		DEV_STATS_INC(ndev, rx_length_errors);
	else if (status & DESC_RX_OVERFLOW)
		DEV_STATS_INC(ndev, rx_over_errors);
	else if (!(status & DESC_RX_ERR))
		return true;

	DEV_STATS_INC(ndev, rx_errors);

	return false;
}

static void bcmbca_sp_rx_offload(struct bcmbca_sp *priv, struct sk_buff *skb,
				 u32 status, u32 info)
{
	if (!(info & (RSB_INFO_TCP | RSB_INFO_UDP)) || info & RSB_INFO_FRAGMENT)
		return;

	if (priv->ndev->features & NETIF_F_RXCSUM && status & DESC_RX_L4_CSUM_OK)
		skb->ip_summed = CHECKSUM_UNNECESSARY;

	/* RPS uses the upper bits of the hash, the hardware provides 16 bits */
	if (priv->ndev->features & NETIF_F_RXHASH)
		skb_set_hash(skb, __hash_32(FIELD_GET(RSB_INFO_HASH, info)),
			     PKT_HASH_TYPE_L4);
}

static int bcmbca_sp_rx(struct bcmbca_sp *priv, int budget)
{
	struct net_device *ndev = priv->ndev;
	unsigned int packets = 0, bytes = 0;
	struct pcpu_sw_netstats *tstats;
	u16 pidx, discards;
	int done = 0;
	u32 val;

	val = sp_read(priv, RDMA_PINDEX(0));
	pidx = FIELD_GET(RDMA_INDEX, val);
	if (unlikely((u16)(pidx - priv->rx_cons) > SP_RX_RING_SIZE)) {
		if (net_ratelimit())
			netdev_err(ndev,
				   "bogus RDMA producer index %u (consumer %u), restarting\n",
				   pidx, priv->rx_cons);
		schedule_delayed_work(&priv->reset_work, 0);
		return 0;
	}

	/* Frames that found no free buffer */
	discards = FIELD_GET(RDMA_PINDEX_DISCARDS, val);
	if (unlikely(discards != priv->rx_discards)) {
		DEV_STATS_ADD(ndev, rx_missed_errors,
			      (u16)(discards - priv->rx_discards));
		priv->rx_discards = discards;
	}

	while (done < budget && priv->rx_cons != pidx) {
		unsigned int idx = priv->rx_cons % SP_RX_RING_SIZE;
		struct page *page = priv->rx_pages[idx], *new;
		struct bcmbca_sp_rsb *rsb;
		struct sk_buff *skb;
		u32 status, info;
		unsigned int len;

		priv->rx_cons++;
		done++;

		new = page_pool_dev_alloc_pages(priv->page_pool);
		if (unlikely(!new)) {
			DEV_STATS_INC(ndev, rx_dropped);
			continue;
		}
		priv->rx_pages[idx] = new;
		bcmbca_sp_rx_desc_set(priv, idx);

		page_pool_dma_sync_for_cpu(priv->page_pool, page, 0,
					   SP_RX_HEAD_LEN);
		rsb = page_address(page) + SP_RX_BUF_OFFSET;
		status = le32_to_cpu(rsb->status);
		info = le32_to_cpu(rsb->info);

		len = FIELD_GET(DESC_LEN, status);
		if (unlikely(!bcmbca_sp_rx_frame_ok(priv, status, len))) {
			page_pool_recycle_direct(priv->page_pool, page);
			continue;
		}

		if (len > SP_RX_HEAD_LEN)
			page_pool_dma_sync_for_cpu(priv->page_pool, page,
						   SP_RX_HEAD_LEN,
						   len - SP_RX_HEAD_LEN);
		len -= SP_RX_PREFIX_LEN;

		skb = napi_build_skb(page_address(page), PAGE_SIZE);
		if (unlikely(!skb)) {
			page_pool_recycle_direct(priv->page_pool, page);
			DEV_STATS_INC(ndev, rx_dropped);
			continue;
		}

		skb_mark_for_recycle(skb);
		skb_reserve(skb, SP_RX_BUF_OFFSET + SP_RX_PREFIX_LEN);
		skb_put(skb, len);
		bcmbca_sp_rx_offload(priv, skb, status, info);
		skb->protocol = eth_type_trans(skb, ndev);

		packets++;
		bytes += len;

		napi_gro_receive(&priv->rx_napi, skb);
	}

	if (!done)
		return 0;

	sp_write(priv, RDMA_CINDEX(0), priv->rx_cons);

	tstats = this_cpu_ptr(ndev->tstats);
	u64_stats_update_begin(&tstats->syncp);
	u64_stats_add(&tstats->rx_packets, packets);
	u64_stats_add(&tstats->rx_bytes, bytes);
	u64_stats_update_end(&tstats->syncp);

	return done;
}

static int bcmbca_sp_rx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sp *priv = container_of(napi, struct bcmbca_sp, rx_napi);
	int done;

	/* netpoll, the event must stay pending */
	if (unlikely(!budget))
		return 0;

	/* Ack before looking at the ring so that new events are not lost */
	sp_write(priv, SP_INTRL2(SP_IRQ_RX) + INTRL2_CLEAR, BIT(0));

	done = bcmbca_sp_rx(priv, budget);

	if (done < budget && napi_complete_done(napi, done))
		bcmbca_sp_rx_irq_unmask(priv);

	return done;
}

static unsigned int bcmbca_sp_tx_avail(struct bcmbca_sp_txq *txq)
{
	return SP_TX_RING_SIZE - (u16)(READ_ONCE(txq->prod) - READ_ONCE(txq->cons));
}

static void bcmbca_sp_tx_unmap(struct device *dev,
			       const struct bcmbca_sp_tx_slot *slot)
{
	if (slot->head)
		dma_unmap_single(dev, slot->dma, slot->len, DMA_TO_DEVICE);
	else
		dma_unmap_page(dev, slot->dma, slot->len, DMA_TO_DEVICE);
}

static void bcmbca_sp_tx_reclaim(struct bcmbca_sp_txq *txq, int budget)
{
	struct bcmbca_sp *priv = txq->priv;
	unsigned int packets = 0, bytes = 0;
	u16 hw_cons, cons = txq->cons;

	hw_cons = FIELD_GET(TDMA_CONS, sp_read(priv, TDMA_PROD_CONS(txq->id)));
	if (unlikely((u16)(hw_cons - cons) > (u16)(READ_ONCE(txq->prod) - cons))) {
		netdev_err_once(priv->ndev,
				"bogus TDMA consumer index %u (sw %u..%u)\n",
				hw_cons, cons, txq->prod);
		return;
	}

	while (cons != hw_cons) {
		struct bcmbca_sp_tx_slot *slot;

		slot = &txq->slots[cons % SP_TX_RING_SIZE];
		bcmbca_sp_tx_unmap(priv->dev, slot);
		if (slot->skb) {
			packets++;
			bytes += slot->skb->len - TSB_LEN;
			napi_consume_skb(slot->skb, budget);
		}
		cons++;
	}

	/* The slots can be reused once this is visible */
	smp_store_release(&txq->cons, cons);

	netif_subqueue_completed_wake(priv->ndev, txq->id, packets, bytes,
				      bcmbca_sp_tx_avail(txq), SP_TX_WAKE_THRESH);

	if (packets)
		dev_sw_netstats_tx_add(priv->ndev, packets, bytes);
}

static int bcmbca_sp_tx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sp_txq *txq = container_of(napi, struct bcmbca_sp_txq,
						 napi);

	/* Ack before looking at the ring so that new events are not lost */
	sp_write(txq->priv, SP_INTRL2(SP_IRQ_TX + txq->id) + INTRL2_CLEAR,
		 BIT(txq->id));

	bcmbca_sp_tx_reclaim(txq, budget);

	if (budget && napi_complete_done(napi, 0))
		bcmbca_sp_tx_irq_unmask(txq);

	return 0;
}

static void bcmbca_sp_tx_free(struct bcmbca_sp_txq *txq)
{
	while (txq->cons != txq->prod) {
		struct bcmbca_sp_tx_slot *slot;

		slot = &txq->slots[txq->cons % SP_TX_RING_SIZE];
		bcmbca_sp_tx_unmap(txq->priv->dev, slot);
		dev_kfree_skb_any(slot->skb);
		txq->cons++;
	}
}

/* Puts the status block in front of the frame, returns the descriptor flags */
static int bcmbca_sp_tx_tsb(struct sk_buff *skb)
{
	u32 info = 0, flags = 0;
	__le32 *tsb;
	int err;

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		unsigned int start = skb_checksum_start_offset(skb);
		unsigned int offset = start + skb->csum_offset;

		/* The hardware only handles even positions */
		if (unlikely(offset > FIELD_MAX(TSB_CSUM_OFFSET) ||
			     (start | offset) & 1)) {
			err = skb_checksum_help(skb);
			if (err)
				return err;
		} else {
			info = FIELD_PREP(TSB_CSUM_START, start) |
			       FIELD_PREP(TSB_CSUM_OFFSET, offset) |
			       TSB_CSUM_LENGTH_VALID;
			if (skb->csum_offset == offsetof(struct udphdr, check))
				info |= TSB_CSUM_UDP;
			flags = DESC_TX_L4_CSUM;
		}
	}

	err = skb_cow_head(skb, TSB_LEN);
	if (err)
		return err;

	tsb = skb_push(skb, TSB_LEN);
	put_unaligned_le32(info, &tsb[0]);
	put_unaligned_le32(0, &tsb[1]);

	return flags;
}

static int bcmbca_sp_tx_map(struct bcmbca_sp_txq *txq, struct sk_buff *skb)
{
	unsigned int i, nr_frags = skb_shinfo(skb)->nr_frags;
	struct device *dev = txq->priv->dev;
	struct bcmbca_sp_tx_slot *slot;

	for (i = 0; i <= nr_frags; i++) {
		slot = &txq->slots[(txq->prod + i) % SP_TX_RING_SIZE];
		slot->head = !i;

		if (!i) {
			slot->len = skb_headlen(skb);
			slot->dma = dma_map_single(dev, skb->data, slot->len,
						   DMA_TO_DEVICE);
		} else {
			const skb_frag_t *frag = &skb_shinfo(skb)->frags[i - 1];

			slot->len = skb_frag_size(frag);
			slot->dma = skb_frag_dma_map(dev, frag, 0, slot->len,
						     DMA_TO_DEVICE);
		}
		if (dma_mapping_error(dev, slot->dma))
			goto err_unmap;
		slot->skb = NULL;
	}
	slot->skb = skb;

	return 0;

err_unmap:
	while (i--) {
		slot = &txq->slots[(txq->prod + i) % SP_TX_RING_SIZE];
		bcmbca_sp_tx_unmap(dev, slot);
	}

	return -ENOMEM;
}

static netdev_tx_t bcmbca_sp_start_xmit(struct sk_buff *skb,
					struct net_device *ndev)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);
	struct bcmbca_sp_txq *txq = &priv->txqs[skb_get_queue_mapping(skb)];
	struct netdev_queue *nq = netdev_get_tx_queue(ndev, txq->id);
	unsigned int i, nr_frags, len;
	u16 prod = txq->prod;
	unsigned long irqflags;
	int flags;

	if (unlikely(bcmbca_sp_tx_avail(txq) < SP_TX_STOP_THRESH)) {
		netif_tx_stop_queue(nq);
		return NETDEV_TX_BUSY;
	}

	/* Segments of GSO packets that were not checked against the MTU */
	if (unlikely(skb->len > SP_MAX_FRAME_LEN))
		goto err_free;

	/* The UniMAC does not pad short frames (PAD_EN is off) */
	if (eth_skb_pad(skb))
		goto err_drop;
	len = skb->len;
	skb_tx_timestamp(skb);

	flags = bcmbca_sp_tx_tsb(skb);
	if (flags < 0 || bcmbca_sp_tx_map(txq, skb))
		goto err_free;
	nr_frags = skb_shinfo(skb)->nr_frags;

	netdev_tx_sent_queue(nq, len);
	/* The completion may run as soon as the first descriptor is written */
	WRITE_ONCE(txq->prod, prod + nr_frags + 1);

	/* All write ports share the latch of the first word */
	spin_lock_irqsave(&priv->desc_lock, irqflags);
	for (i = 0; i <= nr_frags; i++) {
		struct bcmbca_sp_tx_slot *slot;
		u32 val;

		slot = &txq->slots[(prod + i) % SP_TX_RING_SIZE];
		val = FIELD_PREP(DESC_LEN, slot->len) |
		      FIELD_PREP(DESC_ADDR_HI, upper_32_bits(slot->dma));
		if (!i)
			val |= DESC_SOP | DESC_TX_APPEND_CRC | flags;
		if (i == nr_frags)
			val |= DESC_EOP;

		/* The TDMA takes it with the write of the second word */
		sp_write(priv, TDMA_WRITE_PORT_LO(txq->id),
			 lower_32_bits(slot->dma));
		sp_write(priv, TDMA_WRITE_PORT_HI(txq->id), val);
	}
	spin_unlock_irqrestore(&priv->desc_lock, irqflags);

	netif_txq_maybe_stop(nq, bcmbca_sp_tx_avail(txq), SP_TX_STOP_THRESH,
			     SP_TX_WAKE_THRESH);

	return NETDEV_TX_OK;

err_free:
	dev_kfree_skb_any(skb);
err_drop:
	dev_core_stats_tx_dropped_inc(ndev);
	return NETDEV_TX_OK;
}

static void bcmbca_sp_dma_stop(struct bcmbca_sp *priv)
{
	unsigned int q;

	if (bcmbca_sp_hw_stop(priv)) {
		/* Rather leak all buffers than free memory the DMA may access */
		netdev_err(priv->ndev, "DMA did not stop, reboot to use it again\n");
		priv->dma_stuck = true;
		return;
	}

	for (q = 0; q < SP_NUM_TXQ; q++) {
		bcmbca_sp_tx_free(&priv->txqs[q]);
		netdev_tx_reset_subqueue(priv->ndev, q);
	}
}

static int bcmbca_sp_up(struct bcmbca_sp *priv)
{
	unsigned int q;
	int err;

	if (priv->dma_stuck)
		return -EIO;

	bcmbca_sp_umac_init(priv);
	bcmbca_sp_dma_init(priv);

	err = bcmbca_sp_dma_enable(priv);
	if (err) {
		bcmbca_sp_dma_stop(priv);
		return err;
	}

	napi_enable(&priv->rx_napi);
	for (q = 0; q < SP_NUM_TXQ; q++)
		napi_enable(&priv->txqs[q].napi);
	bcmbca_sp_irq_enable(priv);

	phylink_start(priv->phylink);
	netif_tx_wake_all_queues(priv->ndev);
	priv->up = true;

	return 0;
}

static void bcmbca_sp_down(struct bcmbca_sp *priv)
{
	unsigned int q;

	if (!priv->up)
		return;
	priv->up = false;

	phylink_stop(priv->phylink);

	/* NAPI first, so that TX completion cannot wake the queues again */
	napi_disable(&priv->rx_napi);
	for (q = 0; q < SP_NUM_TXQ; q++)
		napi_disable(&priv->txqs[q].napi);
	netif_tx_disable(priv->ndev);
	bcmbca_sp_irq_mask_all(priv);
	synchronize_irq(priv->rx_irq);
	for (q = 0; q < SP_NUM_TXQ; q++)
		synchronize_irq(priv->txqs[q].irq);

	bcmbca_sp_dma_stop(priv);
}

static int bcmbca_sp_open(struct net_device *ndev)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);
	int err;

	if (priv->dma_stuck)
		return -EIO;

	err = phylink_of_phy_connect(priv->phylink, priv->dev->of_node, 0);
	if (err) {
		netdev_err(ndev, "could not attach to PHY: %d\n", err);
		return err;
	}

	err = bcmbca_sp_rx_alloc(priv);
	if (err)
		goto err_disconnect;

	err = bcmbca_sp_up(priv);
	if (err)
		goto err_free;

	return 0;

err_free:
	bcmbca_sp_rx_free(priv);
err_disconnect:
	phylink_disconnect_phy(priv->phylink);
	return err;
}

static int bcmbca_sp_stop(struct net_device *ndev)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	bcmbca_sp_down(priv);
	bcmbca_sp_rx_free(priv);
	phylink_disconnect_phy(priv->phylink);

	return 0;
}

static void bcmbca_sp_reset_work(struct work_struct *work)
{
	struct bcmbca_sp *priv = container_of(to_delayed_work(work),
					      struct bcmbca_sp, reset_work);
	int err;

	rtnl_lock();
	if (netif_running(priv->ndev)) {
		bcmbca_sp_down(priv);
		err = bcmbca_sp_up(priv);
		if (err) {
			netdev_err(priv->ndev, "restart failed: %d\n", err);
			if (!priv->dma_stuck)
				schedule_delayed_work(&priv->reset_work, HZ);
		}
	}
	rtnl_unlock();
}

static void bcmbca_sp_tx_timeout(struct net_device *ndev,
				 unsigned int txqueue)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	netdev_warn(ndev, "TX timeout on queue %u (TDMA %08x), restarting\n",
		    txqueue, sp_read(priv, TDMA_PROD_CONS(txqueue)));
	schedule_delayed_work(&priv->reset_work, 0);
}

static int bcmbca_sp_set_mac_address(struct net_device *ndev, void *addr)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);
	int err;

	err = eth_mac_addr(ndev, addr);
	if (err)
		return err;

	if (netif_running(ndev))
		bcmbca_sp_set_umac_addr(priv);

	return 0;
}

static void bcmbca_sp_set_rx_mode(struct net_device *ndev)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	bcmbca_sp_umac_cmd_maskset(priv, CMD_PROMISC,
				   bcmbca_sp_umac_promisc(priv));
}

static int bcmbca_sp_ioctl(struct net_device *ndev, struct ifreq *ifr,
			   int cmd)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	return phylink_mii_ioctl(priv->phylink, ifr, cmd);
}

static const struct net_device_ops bcmbca_sp_netdev_ops = {
	.ndo_open = bcmbca_sp_open,
	.ndo_stop = bcmbca_sp_stop,
	.ndo_start_xmit = bcmbca_sp_start_xmit,
	.ndo_tx_timeout = bcmbca_sp_tx_timeout,
	.ndo_set_rx_mode = bcmbca_sp_set_rx_mode,
	.ndo_set_mac_address = bcmbca_sp_set_mac_address,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_eth_ioctl = bcmbca_sp_ioctl,
};

static int bcmbca_sp_get_link_ksettings(struct net_device *ndev,
					struct ethtool_link_ksettings *cmd)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	return phylink_ethtool_ksettings_get(priv->phylink, cmd);
}

static int bcmbca_sp_set_link_ksettings(struct net_device *ndev,
					const struct ethtool_link_ksettings *cmd)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	return phylink_ethtool_ksettings_set(priv->phylink, cmd);
}

static int bcmbca_sp_nway_reset(struct net_device *ndev)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	return phylink_ethtool_nway_reset(priv->phylink);
}

static void bcmbca_sp_get_pauseparam(struct net_device *ndev,
				     struct ethtool_pauseparam *pause)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	phylink_ethtool_get_pauseparam(priv->phylink, pause);
}

static int bcmbca_sp_set_pauseparam(struct net_device *ndev,
				    struct ethtool_pauseparam *pause)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	return phylink_ethtool_set_pauseparam(priv->phylink, pause);
}

static u32 bcmbca_sp_mib_read(struct net_device *ndev, u32 offset)
{
	return sp_read(netdev_priv(ndev), SP_MIB + offset);
}

static void bcmbca_sp_get_pause_stats(struct net_device *ndev,
				      struct ethtool_pause_stats *stats)
{
	stats->tx_pause_frames = bcmbca_sp_mib_read(ndev, MIB_GTXPF);
	stats->rx_pause_frames = bcmbca_sp_mib_read(ndev, MIB_GRXPF);
}

static void bcmbca_sp_get_eth_mac_stats(struct net_device *ndev,
					struct ethtool_eth_mac_stats *stats)
{
	stats->FramesTransmittedOK = bcmbca_sp_mib_read(ndev, MIB_GTPOK);
	stats->SingleCollisionFrames = bcmbca_sp_mib_read(ndev, MIB_GTSCL);
	stats->MultipleCollisionFrames = bcmbca_sp_mib_read(ndev, MIB_GTMCL);
	stats->FramesReceivedOK = bcmbca_sp_mib_read(ndev, MIB_GRPOK);
	stats->FrameCheckSequenceErrors = bcmbca_sp_mib_read(ndev, MIB_GRFCS);
	stats->AlignmentErrors = bcmbca_sp_mib_read(ndev, MIB_GRALN);
	stats->FramesWithDeferredXmissions = bcmbca_sp_mib_read(ndev, MIB_GTDRF);
	stats->LateCollisions = bcmbca_sp_mib_read(ndev, MIB_GTLCL);
	stats->FramesAbortedDueToXSColls = bcmbca_sp_mib_read(ndev, MIB_GTXCL);
	stats->MulticastFramesXmittedOK = bcmbca_sp_mib_read(ndev, MIB_GTMCA);
	stats->BroadcastFramesXmittedOK = bcmbca_sp_mib_read(ndev, MIB_GTBCA);
	stats->FramesWithExcessiveDeferral = bcmbca_sp_mib_read(ndev, MIB_GTEDF);
	stats->MulticastFramesReceivedOK = bcmbca_sp_mib_read(ndev, MIB_GRMCA);
	stats->BroadcastFramesReceivedOK = bcmbca_sp_mib_read(ndev, MIB_GRBCA);
}

static void bcmbca_sp_get_eth_ctrl_stats(struct net_device *ndev,
					 struct ethtool_eth_ctrl_stats *stats)
{
	stats->MACControlFramesTransmitted = bcmbca_sp_mib_read(ndev, MIB_GTXCF);
	stats->MACControlFramesReceived = bcmbca_sp_mib_read(ndev, MIB_GRXCF);
	stats->UnsupportedOpcodesReceived = bcmbca_sp_mib_read(ndev, MIB_GRXUO);
}

static const struct ethtool_rmon_hist_range bcmbca_sp_rmon_ranges[] = {
	{    0,   64},
	{   65,  127},
	{  128,  255},
	{  256,  511},
	{  512, 1023},
	{ 1024, 1518},
	{ 1519, 2047},
	{}
};

static void bcmbca_sp_get_rmon_stats(struct net_device *ndev,
				     struct ethtool_rmon_stats *stats,
				     const struct ethtool_rmon_hist_range **ranges)
{
	unsigned int i;

	*ranges = bcmbca_sp_rmon_ranges;

	stats->undersize_pkts = bcmbca_sp_mib_read(ndev, MIB_RRUND);
	stats->oversize_pkts = bcmbca_sp_mib_read(ndev, MIB_GROVR);
	stats->fragments = bcmbca_sp_mib_read(ndev, MIB_RRFRG);
	stats->jabbers = bcmbca_sp_mib_read(ndev, MIB_GRJBR);

	for (i = 0; i < 6; i++) {
		stats->hist[i] = bcmbca_sp_mib_read(ndev, MIB_GR64 + 4 * i);
		stats->hist_tx[i] = bcmbca_sp_mib_read(ndev, MIB_TR64 + 4 * i);
	}
	stats->hist[i] = bcmbca_sp_mib_read(ndev, MIB_GR2047);
	stats->hist_tx[i] = bcmbca_sp_mib_read(ndev, MIB_TR2047);
}

static const char bcmbca_sp_stat_names[][ETH_GSTRING_LEN] = {
	"rbuf_overflow_discards",
	"rbuf_error_packets",
};

static int bcmbca_sp_get_sset_count(struct net_device *ndev, int sset)
{
	return sset == ETH_SS_STATS ? ARRAY_SIZE(bcmbca_sp_stat_names) :
				      -EOPNOTSUPP;
}

static void bcmbca_sp_get_strings(struct net_device *ndev, u32 sset, u8 *data)
{
	if (sset == ETH_SS_STATS)
		memcpy(data, bcmbca_sp_stat_names, sizeof(bcmbca_sp_stat_names));
}

static void bcmbca_sp_get_ethtool_stats(struct net_device *ndev,
					struct ethtool_stats *stats, u64 *data)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	data[0] = sp_read(priv, RBUF_OVFL_DISC_CNTR);
	data[1] = sp_read(priv, RBUF_ERR_PKT_CNTR);
}

static int bcmbca_sp_get_coalesce(struct net_device *ndev,
				  struct ethtool_coalesce *ec,
				  struct kernel_ethtool_coalesce *kernel_coal,
				  struct netlink_ext_ack *extack)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	ec->rx_max_coalesced_frames = priv->rx_frames;
	ec->rx_coalesce_usecs = priv->rx_usecs;
	ec->tx_max_coalesced_frames = priv->tx_frames;
	ec->tx_coalesce_usecs = priv->tx_usecs;

	return 0;
}

static int bcmbca_sp_set_coalesce(struct net_device *ndev,
				  struct ethtool_coalesce *ec,
				  struct kernel_ethtool_coalesce *kernel_coal,
				  struct netlink_ext_ack *extack)
{
	struct bcmbca_sp *priv = netdev_priv(ndev);

	if (ec->rx_coalesce_usecs > FIELD_MAX(DMA_INTR_USECS) ||
	    ec->tx_coalesce_usecs > FIELD_MAX(DMA_INTR_USECS) ||
	    !ec->rx_max_coalesced_frames || !ec->tx_max_coalesced_frames ||
	    ec->rx_max_coalesced_frames > SP_RX_RING_SIZE / 2 ||
	    ec->tx_max_coalesced_frames > SP_TX_RING_SIZE / 2) {
		NL_SET_ERR_MSG(extack, "value out of range");
		return -EINVAL;
	}

	if ((ec->rx_max_coalesced_frames > 1 && !ec->rx_coalesce_usecs) ||
	    (ec->tx_max_coalesced_frames > 1 && !ec->tx_coalesce_usecs)) {
		NL_SET_ERR_MSG(extack, "more than one frame needs a timeout");
		return -EINVAL;
	}

	priv->rx_frames = ec->rx_max_coalesced_frames;
	priv->rx_usecs = ec->rx_coalesce_usecs;
	priv->tx_frames = ec->tx_max_coalesced_frames;
	priv->tx_usecs = ec->tx_coalesce_usecs;
	bcmbca_sp_set_coalesce_regs(priv);

	return 0;
}

static const struct ethtool_ops bcmbca_sp_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_USECS |
				     ETHTOOL_COALESCE_MAX_FRAMES,
	.get_link = ethtool_op_get_link,
	.get_ts_info = ethtool_op_get_ts_info,
	.get_link_ksettings = bcmbca_sp_get_link_ksettings,
	.set_link_ksettings = bcmbca_sp_set_link_ksettings,
	.nway_reset = bcmbca_sp_nway_reset,
	.get_pauseparam = bcmbca_sp_get_pauseparam,
	.set_pauseparam = bcmbca_sp_set_pauseparam,
	.get_coalesce = bcmbca_sp_get_coalesce,
	.set_coalesce = bcmbca_sp_set_coalesce,
	.get_pause_stats = bcmbca_sp_get_pause_stats,
	.get_eth_mac_stats = bcmbca_sp_get_eth_mac_stats,
	.get_eth_ctrl_stats = bcmbca_sp_get_eth_ctrl_stats,
	.get_rmon_stats = bcmbca_sp_get_rmon_stats,
	.get_sset_count = bcmbca_sp_get_sset_count,
	.get_strings = bcmbca_sp_get_strings,
	.get_ethtool_stats = bcmbca_sp_get_ethtool_stats,
};

static struct bcmbca_sp *phylink_config_to_sp(struct phylink_config *config)
{
	return netdev_priv(to_net_dev(config->dev));
}

static void bcmbca_sp_mac_config(struct phylink_config *config,
				 unsigned int mode,
				 const struct phylink_link_state *state)
{
	/* The interface is selected by the misc block */
}

static void bcmbca_sp_mac_link_down(struct phylink_config *config,
				    unsigned int mode,
				    phy_interface_t interface)
{
	struct bcmbca_sp *priv = phylink_config_to_sp(config);

	bcmbca_sp_umac_cmd_maskset(priv, CMD_TX_EN | CMD_RX_EN, 0);

	if (phy_interface_mode_is_rgmii(interface))
		writel(IB_STATUS_OVRD, priv->misc->base + MISC_RGMII_IB_STATUS);
}

static void bcmbca_sp_mac_link_up(struct phylink_config *config,
				  struct phy_device *phy, unsigned int mode,
				  phy_interface_t interface, int speed,
				  int duplex, bool tx_pause, bool rx_pause)
{
	struct bcmbca_sp *priv = phylink_config_to_sp(config);
	u32 ib_status = IB_STATUS_OVRD | IB_STATUS_LINK;
	u32 cmd, ipg;

	switch (speed) {
	case SPEED_1000:
		cmd = CMD_SPEED_1000 << CMD_SPEED_SHIFT;
		ib_status |= IB_STATUS_SPEED_1000;
		ipg = 0x05;
		break;
	case SPEED_100:
		cmd = CMD_SPEED_100 << CMD_SPEED_SHIFT;
		ib_status |= IB_STATUS_SPEED_100;
		ipg = 0x0a;
		break;
	case SPEED_10:
		cmd = CMD_SPEED_10 << CMD_SPEED_SHIFT;
		ipg = 0x0a;
		break;
	default:
		netdev_err(priv->ndev, "unsupported speed %d\n", speed);
		return;
	}

	if (duplex == DUPLEX_HALF)
		cmd |= CMD_HD_EN;
	else
		ib_status |= IB_STATUS_DUPLEX;
	if (!rx_pause)
		cmd |= CMD_RX_PAUSE_IGNORE;
	if (!tx_pause)
		cmd |= CMD_TX_PAUSE_IGNORE;

	/* Speed, duplex and pause may only be changed in reset */
	bcmbca_sp_umac_cmd_maskset(priv, CMD_TX_EN | CMD_RX_EN |
				   CMD_SPEED_MASK << CMD_SPEED_SHIFT |
				   CMD_HD_EN | CMD_RX_PAUSE_IGNORE |
				   CMD_TX_PAUSE_IGNORE, cmd | CMD_SW_RESET);

	sp_maskset(priv, SP_UMAC + UMAC_HD_BKP_CTRL,
		   IPG_CONFIG_RX_MASK << IPG_CONFIG_RX_SHIFT,
		   ipg << IPG_CONFIG_RX_SHIFT);

	/* The ASIC team asks for a longer reset at 10 Mbps */
	if (speed == SPEED_10)
		fsleep(1000);

	bcmbca_sp_umac_cmd_maskset(priv, CMD_SW_RESET, 0);

	if (phy_interface_mode_is_rgmii(interface))
		writel(ib_status, priv->misc->base + MISC_RGMII_IB_STATUS);

	bcmbca_sp_umac_cmd_maskset(priv, 0, CMD_TX_EN | CMD_RX_EN);
}

static const struct phylink_mac_ops bcmbca_sp_phylink_ops = {
	.mac_config = bcmbca_sp_mac_config,
	.mac_link_down = bcmbca_sp_mac_link_down,
	.mac_link_up = bcmbca_sp_mac_link_up,
};

/* The misc block provides the MDIO bus, the GPHY and the RGMII crossbar */
static int bcmbca_sp_get_misc(struct bcmbca_sp *priv, u32 *id)
{
	struct platform_device *pdev;
	struct of_phandle_args args;
	struct device_link *link;
	int err;

	err = of_parse_phandle_with_fixed_args(priv->dev->of_node,
					       "brcm,systemport-misc", 1, 0,
					       &args);
	if (err)
		return dev_err_probe(priv->dev, err,
				     "invalid brcm,systemport-misc\n");

	*id = args.args[0];
	if (*id > 1 || !of_device_is_available(args.np)) {
		of_node_put(args.np);
		return dev_err_probe(priv->dev, -ENODEV,
				     "no sysport-misc for instance %u\n", *id);
	}

	pdev = of_find_device_by_node(args.np);
	of_node_put(args.np);
	if (!pdev)
		return dev_err_probe(priv->dev, -EPROBE_DEFER,
				     "waiting for sysport-misc\n");

	link = device_link_add(priv->dev, &pdev->dev,
			       DL_FLAG_AUTOREMOVE_CONSUMER);
	priv->misc = platform_get_drvdata(pdev);
	put_device(&pdev->dev);
	if (!link)
		return dev_err_probe(priv->dev, -EINVAL,
				     "failed to link to sysport-misc\n");
	if (!priv->misc)
		return dev_err_probe(priv->dev, -EPROBE_DEFER,
				     "waiting for sysport-misc\n");

	return 0;
}

static int bcmbca_sp_rgmii_init(struct bcmbca_sp *priv, u32 id)
{
	struct device_node *np = priv->dev->of_node;
	u32 tx_ps = 0, rx_ps = 0;

	of_property_read_u32(np, "tx-internal-delay-ps", &tx_ps);
	of_property_read_u32(np, "rx-internal-delay-ps", &rx_ps);

	/* The clocks can be delayed by 2 ns or not at all */
	if ((tx_ps && tx_ps != 2000) || (rx_ps && rx_ps != 2000))
		return dev_err_probe(priv->dev, -EINVAL,
				     "invalid internal delays (TX %u ps, RX %u ps)\n",
				     tx_ps, rx_ps);

	bcm47622_misc_rgmii_init(priv->misc, id, tx_ps, rx_ps);

	return 0;
}

static void bcmbca_sp_free_rx_ring(void *data)
{
	struct bcmbca_sp *priv = data;

	/* Rather leak the ring too than free memory the RDMA may access */
	if (!priv->dma_stuck)
		dma_free_coherent(priv->dev, SP_RX_RING_BYTES, priv->rx_ring,
				  priv->rx_ring_dma);
}

static void bcmbca_sp_destroy_phylink(void *data)
{
	phylink_destroy(data);
}

/* One line for the RX ring and one for each TX queue, served by its own CPU */
static int bcmbca_sp_request_irqs(struct bcmbca_sp *priv,
				  struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const char *name;
	unsigned int q;
	int err;

	priv->rx_irq = platform_get_irq(pdev, SP_IRQ_RX);
	if (priv->rx_irq < 0)
		return priv->rx_irq;
	name = devm_kasprintf(dev, GFP_KERNEL, "%s-rx", dev_name(dev));
	if (!name)
		return -ENOMEM;
	err = devm_request_irq(dev, priv->rx_irq, bcmbca_sp_rx_isr, 0, name,
			       priv);
	if (err)
		return err;

	for (q = 0; q < SP_NUM_TXQ; q++) {
		struct bcmbca_sp_txq *txq = &priv->txqs[q];

		txq->irq = platform_get_irq(pdev, SP_IRQ_TX + q);
		if (txq->irq < 0)
			return txq->irq;
		name = devm_kasprintf(dev, GFP_KERNEL, "%s-tx%u", dev_name(dev), q);
		if (!name)
			return -ENOMEM;
		err = devm_request_irq(dev, txq->irq, bcmbca_sp_tx_isr, 0,
				       name, txq);
		if (err)
			return err;
	}

	return 0;
}

static int bcmbca_sp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	phy_interface_t phy_mode;
	struct bcmbca_sp *priv;
	struct net_device *ndev;
	unsigned int q;
	u32 id, rev;
	int err;

	ndev = devm_alloc_etherdev_mqs(dev, sizeof(*priv), SP_NUM_TXQ, 1);
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, dev);
	ndev->dev.of_node = np;

	priv = netdev_priv(ndev);
	priv->dev = dev;
	priv->ndev = ndev;
	spin_lock_init(&priv->umac_lock);
	spin_lock_init(&priv->desc_lock);
	priv->rx_frames = SP_RX_FRAMES;
	priv->rx_usecs = SP_RX_USECS;
	priv->tx_frames = SP_TX_FRAMES;
	priv->tx_usecs = SP_TX_USECS;

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	/* The SYSTEMPORT power domain is expected to be on (CFE / PMC) */
	rev = sp_read(priv, TOPCTRL_REV);
	if (rev == ~0U || rev == 0xdeadbeef)
		return dev_err_probe(dev, -ENODEV,
				     "SYSTEMPORT revision reads %08x, block powered off?\n",
				     rev);

	/* The bootloader may have left the DMA running */
	bcmbca_sp_irq_mask_all(priv);
	err = bcmbca_sp_hw_stop(priv);
	if (err)
		return err;

	err = of_get_phy_mode(np, &phy_mode);
	if (err)
		return dev_err_probe(dev, err, "invalid phy-mode\n");

	err = bcmbca_sp_get_misc(priv, &id);
	if (err)
		return err;

	if (phy_interface_mode_is_rgmii(phy_mode)) {
		err = bcmbca_sp_rgmii_init(priv, id);
		if (err)
			return err;
	}

	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (err)
		return dev_err_probe(dev, err, "failed to set DMA mask\n");

	priv->rx_ring = dma_alloc_coherent(dev, SP_RX_RING_BYTES,
					   &priv->rx_ring_dma, GFP_KERNEL);
	if (!priv->rx_ring)
		return -ENOMEM;
	err = devm_add_action_or_reset(dev, bcmbca_sp_free_rx_ring, priv);
	if (err)
		return err;

	err = of_get_ethdev_address(np, ndev);
	if (err == -EPROBE_DEFER)
		return err;
	if (err) {
		eth_hw_addr_random(ndev);
		dev_info(dev, "using random MAC address %pM\n", ndev->dev_addr);
	}

	ndev->netdev_ops = &bcmbca_sp_netdev_ops;
	ndev->ethtool_ops = &bcmbca_sp_ethtool_ops;
	ndev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	/* 1982, a DSA tag (e.g. 8 bytes for rtl8_4) is part of the MTU */
	ndev->max_mtu = SP_MAX_FRAME_LEN - ETH_HLEN - 2 * VLAN_HLEN;
	ndev->priv_flags |= IFF_LIVE_ADDR_CHANGE;
	/* The status block goes into the skb */
	ndev->priv_flags &= ~IFF_TX_SKB_SHARING;
	ndev->needed_headroom = TSB_LEN;
	ndev->vlan_features = NETIF_F_SG | NETIF_F_HW_CSUM;
	ndev->hw_features = NETIF_F_SG | NETIF_F_HW_CSUM | NETIF_F_RXCSUM |
			    NETIF_F_RXHASH;
	ndev->features |= ndev->hw_features;

	priv->phylink_config.dev = &ndev->dev;
	priv->phylink_config.type = PHYLINK_NETDEV;
	priv->phylink_config.mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
						MAC_10 | MAC_100 | MAC_1000FD;
	__set_bit(PHY_INTERFACE_MODE_GMII,
		  priv->phylink_config.supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_INTERNAL,
		  priv->phylink_config.supported_interfaces);
	phy_interface_set_rgmii(priv->phylink_config.supported_interfaces);

	priv->phylink = phylink_create(&priv->phylink_config,
				       of_fwnode_handle(np), phy_mode,
				       &bcmbca_sp_phylink_ops);
	if (IS_ERR(priv->phylink))
		return dev_err_probe(dev, PTR_ERR(priv->phylink),
				     "failed to create phylink\n");
	err = devm_add_action_or_reset(dev, bcmbca_sp_destroy_phylink,
				       priv->phylink);
	if (err)
		return err;

	err = devm_delayed_work_autocancel(dev, &priv->reset_work, bcmbca_sp_reset_work);
	if (err)
		return err;

	netif_napi_add(ndev, &priv->rx_napi, bcmbca_sp_rx_poll);
	for (q = 0; q < SP_NUM_TXQ; q++) {
		struct bcmbca_sp_txq *txq = &priv->txqs[q];

		txq->priv = priv;
		txq->id = q;
		netif_napi_add_tx(ndev, &txq->napi, bcmbca_sp_tx_poll);
	}

	err = bcmbca_sp_request_irqs(priv, pdev);
	if (err)
		return err;

	err = devm_register_netdev(dev, ndev);
	if (err)
		return err;

	for (q = 0; q < SP_NUM_TXQ; q++)
		netif_set_xps_queue(ndev,
				    cpumask_of(cpumask_local_spread(q, NUMA_NO_NODE)),
				    q);

	netdev_info(ndev, "SYSTEMPORT rev %08x, %s\n", rev, phy_modes(phy_mode));

	return 0;
}

static const struct of_device_id bcmbca_sp_of_match[] = {
	{ .compatible = "brcm,bcm6755-systemport" },
	{}
};
MODULE_DEVICE_TABLE(of, bcmbca_sp_of_match);

static struct platform_driver bcmbca_sp_driver = {
	.driver = {
		.name = "bcmbca-sysport",
		.of_match_table = bcmbca_sp_of_match,
	},
	.probe = bcmbca_sp_probe,
};

static struct platform_driver * const bcmbca_sp_drivers[] = {
	&bcm47622_misc_driver,
	&bcmbca_sp_driver,
};

static int __init bcmbca_sp_init(void)
{
	return platform_register_drivers(bcmbca_sp_drivers,
					 ARRAY_SIZE(bcmbca_sp_drivers));
}
module_init(bcmbca_sp_init);

static void __exit bcmbca_sp_exit(void)
{
	platform_unregister_drivers(bcmbca_sp_drivers,
				    ARRAY_SIZE(bcmbca_sp_drivers));
}
module_exit(bcmbca_sp_exit);

MODULE_DESCRIPTION("Broadcom BCA SYSTEMPORT v2 Ethernet driver");
MODULE_LICENSE("GPL");
