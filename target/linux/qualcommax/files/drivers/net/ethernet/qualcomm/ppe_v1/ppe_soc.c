// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/* What the chips of the family have. No other file asks which chip it runs on. */

#include <linux/bitfield.h>
#include <linux/kernel.h>

#include "ppe.h"

static const char * const ppe_ipq8074_misc[] = {
	"bus_read_error",
	"bus_write_error",
	"receive_fifo_full",
	"receive_buffer_size",
	"transmit_memory_full",
	"completion_memory_full",
	"frame_too_long",
	"frame_too_short",
	"frame_and_buffer_length_differ",
};

static const char * const ppe_ipq6018_misc[] = {
	"bus_read_error",
	"bus_write_error",
	"receive_fifo_full",
	"receive_buffer_size",
	"transmit_memory_full",
	"completion_memory_full",
	"frame_and_buffer_length_differ",
	"transmit_timeout",
};

/*
 * The turns are those of Qualcomm's switch driver, which fit the clock of each
 * chip and the fastest links its ports can have.
 */
static const u8 ppe_ipq8074_psch_tdm[PPE_PSCH_SLOTS] = {
	0x60, 0x45, 0x06, 0x50, 0x67, 0x05, 0x76, 0x50, 0x61, 0x05,
	0x10, 0x56, 0x02, 0x65, 0x20, 0x56, 0x07, 0x60, 0x75, 0x06,
	0x53, 0x60, 0x35, 0x06, 0x50, 0x64, 0x05, 0x46, 0x50, 0x67,
	0x05, 0x70, 0x56, 0x01, 0x65, 0x10, 0x56, 0x02, 0x60, 0x25,
	0x06, 0x57, 0x60, 0x75, 0x06, 0x53, 0x60, 0x35, 0x06, 0x54,
};

static const u8 ppe_ipq6018_psch_tdm[PPE_PSCH_SLOTS] = {
	0x06, 0x30, 0x65, 0x01, 0x56, 0x10, 0x64, 0x05, 0x46, 0x50,
	0x67, 0x05, 0x76, 0x50, 0x62, 0x06, 0x25, 0x64, 0x50, 0x46,
	0x07, 0x65, 0x70, 0x56, 0x03, 0x64, 0x30, 0x46, 0x05, 0x61,
	0x50, 0x16, 0x05, 0x67, 0x50, 0x76, 0x04, 0x65, 0x46, 0x50,
	0x62, 0x05, 0x26, 0x50, 0x67, 0x04, 0x76, 0x45, 0x60, 0x53,
};

static const u8 ppe_ipq8074_prx_tdm[PPE_PRX_SLOTS] = {
	0x00, 0x15, 0x05, 0x17, 0x01, 0x16, 0x06, 0x10, 0x00, 0x17,
	0x07, 0x15, 0x05, 0x10, 0x06, 0x16, 0x00, 0x13, 0x02, 0x17,
	0x07, 0x15, 0x05, 0x10, 0x00, 0x16, 0x06, 0x10, 0x07, 0x17,
	0x05, 0x15, 0x00, 0x10, 0x06, 0x16, 0x00, 0x10, 0x07, 0x17,
	0x00, 0x15, 0x05, 0x14, 0x06, 0x16, 0x07, 0x10, 0x00, 0x17,
	0x04, 0x15, 0x05, 0x10, 0x06, 0x16, 0x00, 0x11, 0x07, 0x17,
	0x00, 0x15, 0x05, 0x10, 0x00, 0x16, 0x06, 0x10, 0x07, 0x17,
	0x05, 0x15, 0x00, 0x10, 0x06, 0x16, 0x03, 0x10, 0x07, 0x17,
	0x00, 0x15, 0x05, 0x10, 0x06, 0x16, 0x07, 0x12, 0x00, 0x17,
	0x05, 0x15, 0x06, 0x10, 0x07, 0x16,
};

static const u8 ppe_ipq6018_prx_tdm[PPE_PRX_SLOTS] = {
	0x00, 0x10, 0x05, 0x14, 0x01, 0x15, 0x06, 0x16, 0x00, 0x10,
	0x07, 0x17, 0x04, 0x10, 0x06, 0x15, 0x00, 0x10, 0x02, 0x16,
	0x07, 0x17, 0x05, 0x15, 0x00, 0x10, 0x06, 0x16, 0x07, 0x13,
	0x05, 0x17, 0x00, 0x10, 0x06, 0x15, 0x00, 0x16, 0x07, 0x17,
	0x00, 0x10, 0x05, 0x14, 0x06, 0x16, 0x07, 0x17, 0x00, 0x10,
	0x04, 0x15, 0x05, 0x11, 0x06, 0x16, 0x00, 0x10, 0x07, 0x17,
	0x00, 0x14, 0x05, 0x16, 0x00, 0x10, 0x06, 0x12, 0x07, 0x17,
	0x05, 0x15, 0x00, 0x10, 0x06, 0x16, 0x03, 0x17, 0x07, 0x15,
	0x00, 0x10, 0x05, 0x16, 0x06, 0x10, 0x07, 0x17, 0x00, 0x10,
	0x04, 0x15, 0x06, 0x16, 0x07, 0x17,
};

static bool ppe_mux_shared_lane(phy_interface_t interface)
{
	return interface == PHY_INTERFACE_MODE_QSGMII ||
	       interface == PHY_INTERFACE_MODE_PSGMII;
}

/* PCS 0 has a lane for up to five ports, 1 and 2 one for port 5 and 6. */
static void ppe_ipq8074_mux(struct ppe *ppe, u8 port, u8 channel,
			    phy_interface_t interface, bool xgmac)
{
	u32 mask, val;

	switch (port) {
	case 4:
		mask = PPE_MUX_HPPE_PORT4_PCS0;
		val = PPE_MUX_HPPE_PORT4_PCS0;
		break;
	case 5:
		mask = PPE_MUX_HPPE_PORT5_PCS | PPE_MUX_HPPE_PORT5_GMAC;
		val = FIELD_PREP(PPE_MUX_HPPE_PORT5_PCS,
				 ppe_mux_shared_lane(interface) ? 1 : 2) |
		      (xgmac ? 0 : PPE_MUX_HPPE_PORT5_GMAC);
		break;
	case 6:
		mask = PPE_MUX_HPPE_PORT6_PCS2 | PPE_MUX_HPPE_PORT6_GMAC;
		val = PPE_MUX_HPPE_PORT6_PCS2 |
		      (xgmac ? 0 : PPE_MUX_HPPE_PORT6_GMAC);
		break;
	default:
		return;
	}
	ppe_reg_update(ppe, PPE_TBL_PORT_MUX, 0, mask, val);
}

/* The fifth channel of PCS 0 is port 3's or port 5's. PCS 1 is port 5's. */
static void ppe_ipq6018_mux(struct ppe *ppe, u8 port, u8 channel,
			    phy_interface_t interface, bool xgmac)
{
	if (port == 3 && channel == 4)
		ppe_reg_update(ppe, PPE_TBL_PORT_MUX, 0,
			       PPE_MUX_CPPE_PORT3_PCS | PPE_MUX_CPPE_PCS0_CH4,
			       FIELD_PREP(PPE_MUX_CPPE_PORT3_PCS, 1) |
			       PPE_MUX_CPPE_PCS0_CH4);
	else if (port == 5)
		ppe_reg_update(ppe, PPE_TBL_PORT_MUX, 0,
			       PPE_MUX_CPPE_PORT5_PCS |
			       PPE_MUX_CPPE_PORT5_XGMAC |
			       (channel == 4 ? PPE_MUX_CPPE_PCS0_CH4 : 0),
			       FIELD_PREP(PPE_MUX_CPPE_PORT5_PCS, channel != 4) |
			       (xgmac ? PPE_MUX_CPPE_PORT5_XGMAC : 0));
}

/*
 * VSI 0 has the ports outside every bridge, VSI 31 the frames no VLAN of a
 * filtering port takes and VSI 30 those for interfaces of other devices. Port
 * numbers from 64 on can be given to such interfaces and to clients. The first
 * 40 L3 interfaces belong to the 32 VSIs and 8 ports.
 */
#define PPE_SOC_RES(_nexthops)						\
	.res = {							\
		[PPE_RES_VSI]		= { 1, 30 },			\
		[PPE_RES_XLT_LOOP]	= { 0, 8 },			\
		[PPE_RES_XLT_TC]	= { 8, 16 },			\
		[PPE_RES_XLT_PORT]	= { 24, 38 },			\
		[PPE_RES_ACL_LIST]	= { 0, 64 },			\
		[PPE_RES_METER]		= { 0, 512 },			\
		[PPE_RES_QUEUE]		= { 0, 256 },			\
		[PPE_RES_NODE]		= { 0, 64 },			\
		[PPE_RES_DRR]		= { 0, 160 },			\
		[PPE_RES_VPORT]		= { 64, 192 },			\
		[PPE_RES_NEXTHOP]	= { 0, _nexthops },		\
		[PPE_RES_EG_L3_IF]	= { 40, 216 },			\
		[PPE_RES_PUB_IP]	= { 0, 16 },			\
		[PPE_RES_MY_MAC]	= { 0, 8 },			\
	}

const struct ppe_soc ppe_soc_ipq8074 = {
	.name = "ipq8074",
	.ports = 8,
	.gmacs = 6,
	.xgmacs = 2,
	.bm_shared = 1400,
	.bm_ceiling = 250,
	.buffers = 2000,
	.queue_ceiling = 400,
	.mcast_ceiling = 250,
	.psch_tdm = ppe_ipq8074_psch_tdm,
	.prx_tdm = ppe_ipq8074_prx_tdm,
	.mux = ppe_ipq8074_mux,
	.edma = {
		.txcmpl = PPE_EDMA + 0x19000,
		.txint = PPE_EDMA + 0x21000,
		.misc = ppe_ipq8074_misc,
		.misc_mask = 0x1ff,
		.misc_fatal = 0x1cb,
		.txdesc_rings = 24,
		.txcmpl_rings = 8,
		.rxfill_rings = 8,
		.rxdesc_rings = 16,
		.min_len = 33,
	},
	PPE_SOC_RES(2560),
};

static const struct ppe_tbl_fix ppe_ipq6018_fix[] = {
	{ PPE_TBL_GMAC_ENABLE,		0, 5 },
	{ PPE_TBL_GMAC_SPEED,		0, 5 },
	{ PPE_TBL_GMAC_CTRL2,		0, 5 },
	{ PPE_TBL_GMAC_DBG_CTRL,	0, 5 },
	{ PPE_TBL_GMAC_JUMBO,		0, 5 },
	{ PPE_TBL_GMAC_MIB_CTRL,	0, 5 },
	{ PPE_TBL_LPBK_ENABLE,		0, 1 },
	{ PPE_TBL_LPBK_PPS,		0, 1 },
	{ PPE_TBL_XGMAC_TX_CONF,	0, 1 },
	{ PPE_TBL_XGMAC_RX_CONF,	0, 1 },
	{ PPE_TBL_XGMAC_FILTER,		0, 1 },
	{ PPE_TBL_XGMAC_WATCHDOG,	0, 1 },
	{ PPE_TBL_XGMAC_TX_FC,		0, 1 },
	{ PPE_TBL_XGMAC_RX_FC,		0, 1 },
	{ PPE_TBL_PORT_IN_FORWARD,	0, 0 },	/* in the MRU/MTU entry */
	{ PPE_TBL_PORT_QOS,		0, 0 },	/* in the MRU/MTU entry */
	{ PPE_TBL_PCP_QOS0,		0, 0 },	/* in PRIO_MAP, as the next five */
	{ PPE_TBL_PCP_QOS1,		0, 0 },
	{ PPE_TBL_FLOW_QOS0,		0, 0 },
	{ PPE_TBL_FLOW_QOS1,		0, 0 },
	{ PPE_TBL_DSCP_QOS0,		0, 0 },
	{ PPE_TBL_DSCP_QOS1,		0, 0 },
	{ PPE_TBL_PRIO_MAP,		0, 2592 },
	{ PPE_TBL_MRU_MTU,		0x10, 256 },
	{ PPE_TBL_NEXTHOP,		0, 768 },
	{ PPE_TBL_HOST_FLAT,		0, 768 },
	{ PPE_TBL_FLOW_FLAT,		0, 2048 },
	{ PPE_TBL_FLOW_CNT,		0, 2048 },
};

const struct ppe_soc ppe_soc_ipq6018 = {
	.name = "ipq6018",
	.fix = ppe_ipq6018_fix,
	.num_fix = ARRAY_SIZE(ppe_ipq6018_fix),
	.ports = 7,
	.gmacs = 5,
	.xgmacs = 1,
	.loop_port = 6,
	.bm_shared = 1024,
	.bm_ceiling = 216,
	.buffers = 1506,
	.queue_ceiling = 216,
	.mcast_ceiling = 144,
	.psch_tdm = ppe_ipq6018_psch_tdm,
	.prx_tdm = ppe_ipq6018_prx_tdm,
	.mux = ppe_ipq6018_mux,
	.edma = {
		.txcmpl = PPE_EDMA + 0x79000,
		.txint = PPE_EDMA + 0x91000,
		.misc = ppe_ipq6018_misc,
		.misc_mask = 0xff,
		.misc_fatal = 0x04b,
		.txdesc_rings = 24,
		.txcmpl_rings = 24,
		.rxfill_rings = 8,
		.rxdesc_rings = 16,
		.long_burst = true,
		.long_write = true,
	},
	PPE_SOC_RES(768),
};
