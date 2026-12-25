/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _RTL838X_ETH_H
#define _RTL838X_ETH_H

#define RTETH_MAX_MAC_REGS			3

/* Register definition */

#define RTETH_838X_CPU_PORT			28
#define RTETH_838X_CRC_CPU_RC_CTRL		(0xa4a4)
#define RTETH_838X_CRC_CPU_RC_EN		GENMASK(1, 0)
#define RTETH_838X_DMA_IF_CTRL			(0x9f58)
#define RTETH_838X_DMA_IF_INTR_MSK		(0x9f50)
#define RTETH_838X_DMA_IF_INTR_STS		(0x9f54)
#define RTETH_838X_DMA_IF_PKT_RX_FLTR_CTRL	(0x6b10)
#define RTETH_838X_DMA_IF_PKT_TX_FLTR_CTRL	(0xaa6c)
#define RTETH_838X_DMA_IF_RX_RING_CNTR		(0xb7e8)
#define RTETH_838X_DMA_IF_RX_RING_SIZE		(0xb7e4)
#define RTETH_838X_DMA_RX_BASE			(0x9f00)
#define RTETH_838X_DMA_TX_BASE			(0x9f40)
#define RTETH_838X_MAC_ADDR_CTRL		(0xa9ec)
#define RTETH_838X_MAC_ADDR_CTRL_ALE		(0x6b04)
#define RTETH_838X_MAC_ADDR_CTRL_MAC		(0xa320)
#define RTETH_838X_MAC_FORCE_MODE_CTRL		(0xa104 + RTETH_838X_CPU_PORT * 4)
#define RTETH_838X_MAC_L2_PORT_CTRL		(0xd560 + RTETH_838X_CPU_PORT * 128)
#define RTETH_838X_QM_PKT2CPU_INTPRI_MAP	(0x5f10)
#define RTETH_838X_QM_PKT2CPU_INTPRI_0		(0x5f04)
#define RTETH_838X_QM_PKT2CPU_INTPRI_CNT	3
#define RTETH_838X_RMA_CTRL_0			(0x4300)
#define RTETH_838X_RMA_CTRL_0_SLOW_TRAP		(2 << 2)
/* two bits per address class: 0 forward, 1 drop, 2 trap, 3 flood */
#define RTETH_838X_RMA_CTRL_0_LINK_LOCAL_TRAP	0x000200aa	/* OAM, 02, 03, 0E, 0X */
#define RTETH_838X_RMA_CTRL_0_GROUP_FLOOD	0x003cff00	/* 10, 20, 21, 22, 1X, 2X */
#define RTETH_838X_RMA_CTRL_1			(0x4304)
#define RTETH_838X_RX_CHK_CRC_EN		BIT(3)
#define RTETH_838X_TAG1_PROTO_MASK		GENMASK(15, 8)
#define RTETH_838X_TAG1_PROTO			0x04
/* TX CPU tag: bypass the egress spanning-tree port state and egress VLAN filtering */
#define RTETH_838X_TAG1_BP_FLTR2		BIT(4)
/* TX CPU tag: send to the port mask below, as physical ports, not through a trunk */
#define RTETH_838X_TAG2_AS_DPM			BIT(9)
#define RTETH_838X_TAG2_DPM_PHYSICAL		BIT(8)

#define RTETH_839X_CPU_PORT			52
/* TX CPU tag: send to the port mask below, as physical ports, not through a trunk */
#define RTETH_839X_TAG1_DPM_PHYSICAL		BIT(7)
/* TX CPU tag: bypass the egress spanning-tree port state and egress VLAN filtering */
#define RTETH_839X_TAG1_BP_FLTR2		BIT(0)
#define RTETH_839X_DMA_IF_CTRL			(0x786c)
#define RTETH_839X_DMA_IF_INTR_MSK		(0x7864)
#define RTETH_839X_DMA_IF_INTR_STS		(0x7868)
#define RTETH_839X_DMA_IF_PKT_FLTR_CTRL		(0x1000)
#define RTETH_839X_DMA_IF_RX_RING_CNTR		(0x603c)
#define RTETH_839X_DMA_IF_RX_RING_SIZE		(0x6038)
#define RTETH_839X_DMA_RX_BASE			(0x780c)
#define RTETH_839X_DMA_TX_BASE			(0x784c)
#define RTETH_839X_MAC_ADDR_CTRL		(0x02b4)
#define RTETH_839X_MAC_FORCE_MODE_CTRL		(0x02bc + RTETH_839X_CPU_PORT * 4)
#define RTETH_839X_MAC_L2_PORT_CTRL		(0x8004 + RTETH_839X_CPU_PORT * 128)
#define RTETH_839X_QM_PKT2CPU_INTPRI_MAP	(0x1154)
#define RTETH_839X_QM_PKT2CPU_INTPRI_0		(0x1148)
#define RTETH_839X_QM_PKT2CPU_INTPRI_CNT	3
#define RTETH_839X_RMA_CTRL_0			(0x1200)
#define RTETH_839X_RMA_CTRL_0_SLOW_TRAP		(2 << 4)
#define RTETH_839X_RMA_CTRL_1			(0x1204)
#define RTETH_839X_RMA_CTRL_2			(0x1208)
#define RTETH_839X_RMA_CTRL_3			(0x120c)

#define RTETH_930X_CPU_PORT			28
#define RTETH_930X_CRC_CPU_RC_EN		GENMASK(24, 23)
#define RTETH_930X_DMA_IF_CTRL			(0xe028)
#define RTETH_930X_DMA_IF_INTR_MSK		(0xe010)
#define RTETH_930X_DMA_IF_INTR_STS		(0xe01c)
#define RTETH_930X_DMA_IF_RX_RING_CNTR		(0x7c8c)
#define RTETH_930X_DMA_IF_RX_RING_SIZE		(0x7c60)
#define RTETH_930X_DMA_RX_BASE			(0xdf00)
#define RTETH_930X_DMA_TX_BASE			(0xe000)
#define RTETH_930X_MAC_FORCE_MODE_CTRL		(0xca1c + RTETH_930X_CPU_PORT * 4)
#define RTETH_930X_MAC_L2_ADDR_CTRL		(0xc714)
#define RTETH_930X_MAC_L2_CPU_MAX_LEN_CTRL	(0xa3a0)
#define RTETH_930X_MAC_L2_GLOBAL_CTRL0		(0xc700)
#define RTETH_930X_MAC_L2_PORT_CTRL		(0x3268 + RTETH_930X_CPU_PORT * 64)
#define RTETH_930X_MAC_L2_PORT_MAX_LEN_CTRL	(0x326c + RTETH_930X_CPU_PORT * 64)
#define RTETH_930X_QM_CPUQID2QID_CTRL		(0xa324)
#define RTETH_930X_QM_CPUQID2XGQID_CTRL		(0xa334)
#define RTETH_930X_QM_RSN2CPUQID_CTRL_0		(0xa344)
#define RTETH_930X_QM_RSN2CPUQID_CTRL_CNT	11
/* Trap classes: fields of QM_RSN2CPUQID_CTRL and the QM_FLAG2CPUQID_CTRL after it */
#define RTETH_930X_QM_RSN2CPUQID_OAMPDU		3
#define RTETH_930X_QM_RSN2CPUQID_PTP		8
#define RTETH_930X_QM_RSN2CPUQID_RMA		23
#define RTETH_930X_QM_RSN2CPUQID_RMA_BPDU	15
#define RTETH_930X_QM_RSN2CPUQID_RMA_EAPOL	12
#define RTETH_930X_QM_RSN2CPUQID_RMA_LACP	14
#define RTETH_930X_QM_RSN2CPUQID_RMA_LLDP	13
#define RTETH_930X_QM_RSN2CPUQID_RMA_USR_DEF	7
#define RTETH_930X_RMA_CTRL_0			(0x9e60)

#define RTETH_931X_CPU_PORT			56
#define RTETH_931X_DMA_IF_CTRL			(0x0928)
#define RTETH_931X_DMA_IF_INTR_MSK		(0x0910)
#define RTETH_931X_DMA_IF_INTR_STS		(0x091c)
#define RTETH_931X_DMA_IF_RX_RING_CNTR		(0x20ac)
#define RTETH_931X_DMA_IF_RX_RING_SIZE		(0x2080)
#define RTETH_931X_DMA_RX_BASE			(0x0800)
#define RTETH_931X_DMA_TX_BASE			(0x0900)
#define RTETH_931X_MAC_FORCE_MODE_CTRL		(0x0dcc + RTETH_931X_CPU_PORT * 4)
#define RTETH_931X_MAC_L2_ADDR_CTRL		(0x135c)
#define RTETH_931X_MAC_L2_CPU_MAX_LEN_CTRL	(0x1368)
#define RTETH_931X_MAC_L2_PORT_CTRL		(0x6000 + RTETH_931X_CPU_PORT * 128)
#define RTETH_931X_QM_CPUQID2QID_CTRL		(0xa9d4)
#define RTETH_931X_QM_CPUQID2XGQID_CTRL		(0xa9e4)
#define RTETH_931X_QM_RSN2CPUQID_CTRL_0		(0xa9f4)
#define RTETH_931X_QM_RSN2CPUQID_CTRL_CNT	14
#define RTETH_931X_RMA_CTRL_0			(0x8800)

/* RMA_CTRL_0 action for 01-80-C2-00-00-02 (slow protocols) on RTL93xx */
#define RTETH_93XX_RMA_02_ACT			GENMASK(5, 4)
#define RTETH_93XX_RMA_CTRL_0_SLOW_TRAP		(2 << 4)

/*
 * Reset
 */
#define RTETH_838X_RST_GLB_CTRL_0		(0x003c)
#define RTETH_839X_RST_GLB_CTRL			(0x0014)
#define RTETH_930X_RST_GLB_CTRL_0		(0x000c)
#define RTETH_931X_RST_GLB_CTRL			(0x0400)

/* Switch interrupts */
#define RTETH_839X_IMR_PORT_LINK_STS_CHG	(0x0068)
#define RTETH_839X_ISR_PORT_LINK_STS_CHG	(0x00a0)

/*
 * CPU port MAC control. On RTL93XX the functionality of the MAC port control register is
 * split into MAC_L2_PORT_CTRL and MAC_PORT_CTRL and the L2 register holds the important
 * bits for the driver. To avoid confusion on splitted models use the L2 naming convention
 * for all targets.
 */

/* DMA interrupt control and status registers */
#define RTETH_930X_L2_NTFY_IF_INTR_MSK		(0xe04C)
#define RTETH_930X_L2_NTFY_IF_INTR_STS		(0xe050)

/* TODO: RTL931X_DMA_IF_CTRL has different bits meanings */
#define RTETH_931X_L2_NTFY_IF_INTR_MSK		(0x09E4)
#define RTETH_931X_L2_NTFY_IF_INTR_STS		(0x09E8)

#define RTETH_838X_DMA_IF_TX_CUR_DESC_ADDR_CTRL	(0x9F48)
#define RTETH_930X_DMA_IF_TX_CUR_DESC_ADDR_CTRL	(0xE008)

/* L2 features */

#define RTETH_838X_EEE_TX_TIMER_GIGA_CTRL	(0xaa04)
#define RTETH_838X_EEE_TX_TIMER_GELITE_CTRL	(0xaa08)

/* MAC link state bits */
#define RTETH_FORCE_EN				BIT(0)
#define RTETH_FORCE_LINK_EN			BIT(1)
#define RTETH_NWAY_EN				BIT(2)
#define RTETH_DUPLX_MODE			BIT(3)
#define RTETH_TX_PAUSE_EN			BIT(6)
#define RTETH_RX_PAUSE_EN			BIT(7)

/* L2 Notification DMA interface */
#define RTETH_931X_L2_NTFY_RING_BASE_ADDR	(0x09DC)
#define RTETH_931X_L2_NTFY_RING_CUR_ADDR	(0x09E0)
#define RTETH_931X_L2_NTFY_CTRL			(0xCDC8)
#define RTETH_838X_L2_CTRL_0			(0x3200)
#define RTETH_839X_L2_CTRL_0			(0x3800)
#define RTETH_930X_L2_CTRL			(0x8FD8)
#define RTETH_931X_L2_CTRL			(0xC800)

/* TRAPPING to CPU-PORT */
#define RTETH_838X_SPCL_TRAP_IGMP_CTRL		(0x6984)
#define RTETH_839X_SPCL_TRAP_IGMP_CTRL		(0x1058)

#define RTETH_930X_VLAN_APP_PKT_CTRL		(0xA23C)
#define RTETH_931X_VLAN_APP_PKT_CTRL		(0x96b0)

/* Chip configuration registers of the RTL9310 */
#define RTETH_931X_MEM_ENCAP_INIT		(0x4854)
#define RTETH_931X_MEM_MIB_INIT			(0x7E18)
#define RTETH_931X_MEM_ACL_INIT			(0x40BC)
#define RTETH_931X_MEM_ALE_INIT_0		(0x83F0)
#define RTETH_931X_MEM_ALE_INIT_1		(0x83F4)
#define RTETH_931X_MEM_ALE_INIT_2		(0x82E4)
#define RTETH_931X_MDX_CTRL_RSVD		(0x0fcc)
#define RTETH_931X_PS_SOC_CTRL			(0x13f8)

/* shared CPU tag definitions for RTL930X/RTL931X */
#define RTETH_93XX_TAG1_FWD_MASK		GENMASK(11, 8)

#define RTETH_93XX_TAG1_FWD_ALE			0
#define RTETH_93XX_TAG1_FWD_PHYSICAL		1
#define RTETH_93XX_TAG1_FWD_LOGICAL		2
#define RTETH_93XX_TAG1_FWD_TRUNK		3
#define RTETH_93XX_TAG1_FWD_ONE_HOP		4
#define RTETH_93XX_TAG1_FWD_LOGICAL_ONE_HOP	5
#define RTETH_93XX_TAG1_FWD_UCST_CPU_MIN_PORT	6
#define RTETH_93XX_TAG1_FWD_UCST_CPU		7
#define RTETH_93XX_TAG1_FWD_BCST_CPU		8

#define RTETH_93XX_TAG1_IGNORE_STP_MASK		GENMASK(2, 2)

#define RTETH_RING_OWN_HW			BIT(0)
#define RTETH_RING_WRAP				BIT(1)

#define RTETH_RX_ALIGN_LEN			96
#define RTETH_RX_RING_CTRL			1
#define RTETH_RX_RING_DATA			0
#define RTETH_RX_RING_SIZE			128
#define RTETH_RX_RINGS				2
#define RTETH_TX_RING_SIZE			16
#define RTETH_TX_RINGS				2
#define RTETH_TX_TIMER_DELAY			msecs_to_jiffies(10)
#define RTETH_TX_TRIGGER(ctrl, ring)		((0x16 >> ring) & ctrl->cfg->tx_trigger_mask)

#define RTETH_RX_TRUNCATE_EN_93XX		BIT(6)
#define RTETH_RX_TRUNCATE_EN_83XX		BIT(4)
#define RTETH_TX_PAD_EN_838X			BIT(5)

/* Ethernet header, two stacked VLAN tags (802.1ad QinQ) and FCS */
#define RTETH_FRAME_OVERHEAD			(ETH_HLEN + 2 * VLAN_HLEN + ETH_FCS_LEN)
/* Largest frame each family switches, as its datasheet and DSA rmon range have it */
#define RTETH_838X_MAX_FRAME			10000
#define RTETH_839X_MAX_FRAME			12288
#define RTETH_930X_MAX_FRAME			12288
#define RTETH_931X_MAX_FRAME			12288
#define RTETH_SKB_FRAG_SIZE			1568
#define RTETH_SKB_PAD				MAX(32, L1_CACHE_BYTES)
#define RTETH_SKB_HEADROOM_ALIGNED		(RTETH_SKB_PAD + NET_IP_ALIGN)
#define RTETH_SKB_HEADROOM_UNALIGNED		RTETH_SKB_PAD

/* Define page pool that holds 2KB fragments in 4KB pages and has 8 safety pages */
#define RTETH_PPOOL_FRAG_SIZE			2048
#define RTETH_PPOOL_SIZE			(DIV_ROUND_UP(RTETH_RX_RING_SIZE, \
						 PAGE_SIZE / RTETH_PPOOL_FRAG_SIZE) + 8)

struct rteth_dsa_tag {
	u8			reason;
	u8			queue;
	u16			port;
	u8			l2_offloaded;
	u8			prio;
	u8			sflow;
	bool			crc_error;
};

struct rteth_skb_cb {
	u8			sflow;
	u16			port;
};

#define RTETH_SKB_CB(skb)	((struct rteth_skb_cb *)(skb)->cb)
#define RTETH_93XX_SFLOW_RX	1

struct rteth_frag {
	/* hardware header part as required by SoC */
	dma_addr_t		dma;
	u16			reserved;
	u16			size;
	u16			more:1;
	u16			offset:15;
	u16			len;
	u16			cpu_tag[10];
} __packed __aligned(1);

/* SOC/driver shared coherent ring descriptors */
struct rteth_rx_data {
	dma_addr_t		ring[RTETH_RX_RING_SIZE];
	struct rteth_frag	frag[RTETH_RX_RING_SIZE];
};

struct rteth_tx_data {
	dma_addr_t		ring[RTETH_TX_RING_SIZE];
	struct rteth_frag	frag[RTETH_TX_RING_SIZE];
};

/* driver-only ring descriptors */
struct rteth_rx_info {
	int			id;
	int			slot;
	struct rteth_ctrl	*ctrl;
	struct napi_struct	napi;
	struct page_pool	*pool;
	struct sk_buff		*skb; /* unprocessed SKB from last receive loop */
	bool			more; /* last RX descriptor indicated a continuation */
	struct page		*page[RTETH_RX_RING_SIZE];
	unsigned int		offset[RTETH_RX_RING_SIZE];
};

struct rteth_tx_info {
	unsigned int		send_count;  /* skbs handed to the hardware */
	unsigned int		clean_count; /* skbs released after completion */
	struct sk_buff		*skb[RTETH_TX_RING_SIZE];
};

struct rteth_ctrl {
	const struct rteth_cfg	*cfg;
	struct regmap		*map;
	struct net_device	*dev;
	struct platform_device	*pdev;
	spinlock_t		lock;
	struct mii_bus		*mii_bus;
	struct phylink		*phylink;
	struct phylink_config	phylink_config;
	struct metadata_dst	*dsa_meta[RTETH_931X_CPU_PORT];
	struct metadata_dst	*dsa_meta_trapped[RTETH_931X_CPU_PORT];
	/* receive handling */
	dma_addr_t		rx_dma;
	spinlock_t		rx_lock;
	struct rteth_rx_info	rx_info[RTETH_RX_RINGS];
	struct rteth_rx_data	*rx_data;
	unsigned int		rx_headroom;
	struct sk_buff		*(*create_skb)(struct rteth_rx_info *rx, struct page *page,
					       unsigned int offset, unsigned int frag_len);
	bool			napi_enabled;
	/* transmit handling */
	dma_addr_t		tx_dma;
	spinlock_t		tx_lock;
	struct rteth_tx_info	tx_info[RTETH_TX_RINGS];
	struct rteth_tx_data	*tx_data;
	struct timer_list	tx_timer;
	struct work_struct	reset_work;
	enum {
		RTETH_RESET_DISABLED,
		RTETH_RESET_IDLE,
		RTETH_RESET_PENDING,
	} reset_state; /* protected by tx_lock */
};

struct rteth_cfg {
	int cpu_port;
	int max_mtu;
	int rx_rings;
	int tx_rx_enable;
	int tx_trigger_mask;
	int mac_l2_port_ctrl;
	u32 rma_ctrl_base;
	int qm_pkt2cpu_intpri_map;
	int qm_rsn2cpuqid_ctrl;
	int qm_rsn2cpuqid_cnt;
	const u8 *rx_ctrl_classes;
	int rx_ctrl_classes_cnt;
	int dma_if_intr_sts;
	int dma_if_intr_msk;
	int dma_if_rx_ring_cntr;
	int dma_if_rx_ring_size;
	int l2_ntfy_if_intr_sts;
	int l2_ntfy_if_intr_msk;
	int dma_if_ctrl;
	int mac_force_mode_ctrl;
	int dma_rx_base;
	int dma_tx_base;
	int rst_glb_ctrl;
	bool align_jumbo_frags;	/* split frames need aligned RX buffers */
	bool tx_queue_from_priority;
	u32 mac_reg[RTETH_MAX_MAC_REGS];
	void (*confirm_disable_irqs)(struct rteth_ctrl *ctrl, unsigned long *rings);
	void (*enable_rx_irq)(struct rteth_ctrl *ctrl, int ring);
	void (*create_tx_header)(struct rteth_frag *frag, unsigned int dest_port, int prio);
	bool (*decode_tag)(struct rteth_frag *frag, struct rteth_dsa_tag *tag);
	void (*hw_en_rxtx)(struct rteth_ctrl *ctrl);
	void (*hw_init)(struct rteth_ctrl *ctrl);
	void (*hw_stop)(struct rteth_ctrl *ctrl);
	void (*hw_reset)(struct rteth_ctrl *ctrl);
	int (*init_mac)(struct rteth_ctrl *ctrl);
	void (*set_hol)(struct rteth_ctrl *ctrl);
	void (*set_max_packet_length)(struct rteth_ctrl *ctrl, int len);
	void (*update_counter)(struct rteth_ctrl *ctrl, int ring, int released);
	void (*set_rx_mode)(struct net_device *dev);
};


#endif /* _RTL838X_ETH_H */
