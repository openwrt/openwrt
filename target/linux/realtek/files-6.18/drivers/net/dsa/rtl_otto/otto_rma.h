/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_RMA_H
#define _OTTO_RMA_H

#include <linux/types.h>

struct otto_dsa_priv;

enum otto_rma_type {
	OTTO_RMA_BPDU,
	OTTO_RMA_PTP,
	OTTO_RMA_PTP_UDP,
	OTTO_RMA_PTP_ETH2,
	OTTO_RMA_LLDP,
	OTTO_RMA_EAPOL,
	OTTO_RMA_GRATARP,
};

/* RTL83xx uses the first four values directly in two-bit action fields. */
enum otto_rma_action {
	OTTO_RMA_FORWARD = 0,
	OTTO_RMA_DROP,
	OTTO_RMA_TRAP2CPU,
	OTTO_RMA_FLOODALL,
	OTTO_RMA_TRAP2MASTERCPU,
	OTTO_RMA_COPY2CPU,
};

struct otto_rma_cfg {
	void (*set_action)(struct otto_dsa_priv *priv, int port,
			   enum otto_rma_type type, enum otto_rma_action action);
	u32 fld_pmask;
	u32 bpdu_fld_pmask;
	u32 eapol_ctrl;		/* Global on RTL83xx, zero for per-port control */
};

extern const struct otto_rma_cfg otto_rma_838x_cfg;
extern const struct otto_rma_cfg otto_rma_839x_cfg;
extern const struct otto_rma_cfg otto_rma_930x_cfg;
extern const struct otto_rma_cfg otto_rma_931x_cfg;

void otto_rma_setup(struct otto_dsa_priv *priv);
void otto_rma_setup_global(struct otto_dsa_priv *priv);

#endif /* _OTTO_RMA_H */
