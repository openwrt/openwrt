// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/kernel.h>
#include <linux/regmap.h>

#include "otto_dsa.h"
#include "otto_rma.h"

#define RTL838X_RMA_BPDU_FLD_PMSK		(0x4348)
#define RTL838X_SPCL_TRAP_EAPOL_CTRL		(0x6988)
#define RTL838X_RMA_BPDU_CTRL			(0x4330)
#define RTL838X_RMA_PTP_CTRL			(0x4338)
#define RTL838X_RMA_LLDP_CTRL			(0x4340)

#define RTL839X_RMA_BPDU_FLD_PMSK		(0x125C)
#define RTL839X_SPCL_TRAP_EAPOL_CTRL		(0x105C)
#define RTL839X_RMA_BPDU_CTRL			(0x122C)
#define RTL839X_RMA_PTP_CTRL			(0x123C)
#define RTL839X_RMA_LLDP_CTRL			(0x124C)

#define RTL930X_RMA_FLD_PMSK			(0x9F14)
#define RTL930X_RMA_BPDU_FLD_PMSK		(0x9F18)
#define RTL930X_RMA_BPDU_CTRL			(0x9E7C)
#define RTL930X_RMA_PTP_CTRL			(0x9E88)
#define RTL930X_RMA_LLDP_CTRL			(0x9EFC)
#define RTL930X_RMA_EAPOL_CTRL			(0x9F08)
#define RTL930X_SPCL_TRAP_PORT_CTRL		(0xA1A0)

#define RTL931X_RMA_FLD_PMSK			(0x8948)
#define RTL931X_RMA_BPDU_FLD_PMSK		(0x8950)
#define RTL931X_RMA_BPDU_CTRL			(0x881C)
#define RTL931X_RMA_PTP_CTRL			(0x8834)
#define RTL931X_RMA_LLDP_CTRL			(0x8918)
#define RTL931X_RMA_EAPOL_CTRL			(0x8930)
#define RTL931X_TRAP_ARP_GRAT_PORT_ACT		(0x8C04)

static void otto_rma_838x_set_action(struct otto_dsa_priv *priv, int port,
				     enum otto_rma_type type, enum otto_rma_action action)
{
	switch (type) {
	case OTTO_RMA_BPDU:
		regmap_write_bits(priv->map, RTL838X_RMA_BPDU_CTRL + ((port >> 4) << 2),
				  GENMASK(1, 0) << ((port & 0xf) << 1),
				  (u32)(action & 0x3) << ((port & 0xf) << 1));
		break;
	case OTTO_RMA_PTP:
		regmap_write_bits(priv->map, RTL838X_RMA_PTP_CTRL + ((port >> 4) << 2),
				  GENMASK(1, 0) << ((port & 0xf) << 1),
				  (u32)(action & 0x3) << ((port & 0xf) << 1));
		break;
	case OTTO_RMA_LLDP:
		regmap_write_bits(priv->map, RTL838X_RMA_LLDP_CTRL + ((port >> 4) << 2),
				  GENMASK(1, 0) << ((port & 0xf) << 1),
				  (u32)(action & 0x3) << ((port & 0xf) << 1));
		break;
	default:
		break;
	}
}

static void otto_rma_839x_set_action(struct otto_dsa_priv *priv, int port,
				     enum otto_rma_type type, enum otto_rma_action action)
{
	switch (type) {
	case OTTO_RMA_BPDU:
		regmap_write_bits(priv->map, RTL839X_RMA_BPDU_CTRL + ((port >> 4) << 2),
				  GENMASK(1, 0) << ((port & 0xf) << 1),
				  (u32)(action & 0x3) << ((port & 0xf) << 1));
		break;
	case OTTO_RMA_PTP:
		regmap_write_bits(priv->map, RTL839X_RMA_PTP_CTRL + ((port >> 4) << 2),
				  GENMASK(1, 0) << ((port & 0xf) << 1),
				  (u32)(action & 0x3) << ((port & 0xf) << 1));
		break;
	case OTTO_RMA_LLDP:
		regmap_write_bits(priv->map, RTL839X_RMA_LLDP_CTRL + ((port >> 4) << 2),
				  GENMASK(1, 0) << ((port & 0xf) << 1),
				  (u32)(action & 0x3) << ((port & 0xf) << 1));
		break;
	default:
		break;
	}
}

static void otto_rma_930x_set_action(struct otto_dsa_priv *priv, int port,
				     enum otto_rma_type type, enum otto_rma_action action)
{
	u32 shift;
	u32 value;
	u32 reg;

	/* Gratuitous ARP uses action code 3 for copying to the CPU. */
	if (type == OTTO_RMA_GRATARP && action == OTTO_RMA_COPY2CPU)
		action = OTTO_RMA_TRAP2MASTERCPU;

	/* PTP doesn't allow to flood to all ports */
	if (action == OTTO_RMA_FLOODALL &&
	    (type == OTTO_RMA_PTP || type == OTTO_RMA_PTP_UDP || type == OTTO_RMA_PTP_ETH2)) {
		pr_warn("%s: Port flooding not supported for PTP\n", __func__);
		return;
	}

	switch (action) {
	case OTTO_RMA_FORWARD:
		value = 0;
		break;
	case OTTO_RMA_DROP:
		value = 1;
		break;
	case OTTO_RMA_TRAP2CPU:
		value = 2;
		break;
	case OTTO_RMA_TRAP2MASTERCPU:
		value = 3;
		break;
	case OTTO_RMA_FLOODALL:
		value = 4;
		break;
	default:
		return;
	}

	switch (type) {
	case OTTO_RMA_BPDU:
		reg = RTL930X_RMA_BPDU_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case OTTO_RMA_PTP:
		reg = RTL930X_RMA_PTP_CTRL + port * 4;

		/* udp */
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);

		/* eth2 */
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case OTTO_RMA_PTP_UDP:
		reg = RTL930X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);
		break;
	case OTTO_RMA_PTP_ETH2:
		reg = RTL930X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case OTTO_RMA_LLDP:
		reg = RTL930X_RMA_LLDP_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case OTTO_RMA_EAPOL:
		reg = RTL930X_RMA_EAPOL_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case OTTO_RMA_GRATARP:
		/* The two-bit action field cannot encode FLOODALL (4). */
		if (value > 3) {
			pr_warn("%s: Port flooding not supported for GRATARP\n", __func__);
			return;
		}
		reg = RTL930X_SPCL_TRAP_PORT_CTRL + (port / 16) * 4;
		shift = (port % 16) * 2;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 1, shift), value << shift);
		break;
	}
}

static void otto_rma_931x_set_action(struct otto_dsa_priv *priv, int port,
				     enum otto_rma_type type, enum otto_rma_action action)
{
	u32 shift;
	u32 value;
	u32 reg;

	/* Gratuitous ARP uses action code 3 for copying to the CPU. */
	if (type == OTTO_RMA_GRATARP && action == OTTO_RMA_COPY2CPU)
		action = OTTO_RMA_TRAP2MASTERCPU;

	/* PTP doesn't allow to flood to all ports */
	if (action == OTTO_RMA_FLOODALL &&
	    (type == OTTO_RMA_PTP || type == OTTO_RMA_PTP_UDP || type == OTTO_RMA_PTP_ETH2)) {
		pr_warn("%s: Port flooding not supported for PTP\n", __func__);
		return;
	}

	switch (action) {
	case OTTO_RMA_FORWARD:
		value = 0;
		break;
	case OTTO_RMA_DROP:
		value = 1;
		break;
	case OTTO_RMA_TRAP2CPU:
		value = 2;
		break;
	case OTTO_RMA_TRAP2MASTERCPU:
		value = 3;
		break;
	case OTTO_RMA_FLOODALL:
		value = 4;
		break;
	default:
		return;
	}

	switch (type) {
	case OTTO_RMA_BPDU:
		reg = RTL931X_RMA_BPDU_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case OTTO_RMA_PTP:
		reg = RTL931X_RMA_PTP_CTRL + port * 4;

		/* udp */
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);

		/* eth2 */
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case OTTO_RMA_PTP_UDP:
		reg = RTL931X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);
		break;
	case OTTO_RMA_PTP_ETH2:
		reg = RTL931X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case OTTO_RMA_LLDP:
		reg = RTL931X_RMA_LLDP_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case OTTO_RMA_EAPOL:
		reg = RTL931X_RMA_EAPOL_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case OTTO_RMA_GRATARP:
		/* The two-bit action field cannot encode FLOODALL (4). */
		if (value > 3)
			return;
		reg = RTL931X_TRAP_ARP_GRAT_PORT_ACT + (port / 16) * 4;
		shift = (port % 16) * 2;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 1, shift), value << shift);
		break;
	}
}

static void otto_rma_trap_ports(struct otto_dsa_priv *priv, enum otto_rma_type type)
{
	for (int port = 0; port < priv->r->cpu_port; port++)
		priv->rma->set_action(priv, port, type, OTTO_RMA_TRAP2CPU);
}

void otto_rma_setup(struct otto_dsa_priv *priv)
{
	otto_rma_trap_ports(priv, OTTO_RMA_BPDU);
	otto_rma_trap_ports(priv, OTTO_RMA_LLDP);
	if (!priv->rma->eapol_ctrl)
		otto_rma_trap_ports(priv, OTTO_RMA_EAPOL);
}

static void otto_rma_write_pmask(struct otto_dsa_priv *priv, u32 reg, u64 mask)
{
	if (priv->r->cpu_port >= 32) {
		regmap_write(priv->map, reg, upper_32_bits(mask));
		reg += 4;
	}
	regmap_write(priv->map, reg, lower_32_bits(mask));
}

/* Program global RMA flood masks and the RTL83xx EAPOL trap during probe. */
void otto_rma_setup_global(struct otto_dsa_priv *priv)
{
	u64 mask = GENMASK_ULL(priv->r->cpu_port, 0);

	/* Include the CPU port when forwarding flooded RMA/PTP frames. */
	if (priv->rma->fld_pmask)
		otto_rma_write_pmask(priv, priv->rma->fld_pmask, mask);

	if (!priv->rma->eapol_ctrl)
		return;

	/* Flood BPDUs to all ports, including the CPU port. */
	otto_rma_write_pmask(priv, priv->rma->bpdu_fld_pmask, mask);

	/* Trap EAPOL to the CPU port, bypassing STP and VLAN checks. */
	regmap_write(priv->map, priv->rma->eapol_ctrl, 7);
}

const struct otto_rma_cfg otto_rma_838x_cfg = {
	.set_action = otto_rma_838x_set_action,
	.bpdu_fld_pmask = RTL838X_RMA_BPDU_FLD_PMSK,
	.eapol_ctrl = RTL838X_SPCL_TRAP_EAPOL_CTRL,
};

const struct otto_rma_cfg otto_rma_839x_cfg = {
	.set_action = otto_rma_839x_set_action,
	.bpdu_fld_pmask = RTL839X_RMA_BPDU_FLD_PMSK,
	.eapol_ctrl = RTL839X_SPCL_TRAP_EAPOL_CTRL,
};

const struct otto_rma_cfg otto_rma_930x_cfg = {
	.set_action = otto_rma_930x_set_action,
	.fld_pmask = RTL930X_RMA_FLD_PMSK,
	.bpdu_fld_pmask = RTL930X_RMA_BPDU_FLD_PMSK,
};

const struct otto_rma_cfg otto_rma_931x_cfg = {
	.set_action = otto_rma_931x_set_action,
	.fld_pmask = RTL931X_RMA_FLD_PMSK,
	.bpdu_fld_pmask = RTL931X_RMA_BPDU_FLD_PMSK,
};
