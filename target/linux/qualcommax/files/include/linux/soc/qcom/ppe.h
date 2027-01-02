/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Frames that a wireless device has received, for the packet engine of the SoC
 *
 * Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de>
 */

#ifndef __LINUX_SOC_QCOM_PPE_H
#define __LINUX_SOC_QCOM_PPE_H

#include <linux/kconfig.h>
#include <linux/types.h>

struct net_device;
struct ppe_lane;
struct xdp_frame;

#if IS_ENABLED(CONFIG_QCOM_PPE_V1)
struct ppe_lane *qcom_ppe_rx_find(const struct net_device *dev);
int qcom_ppe_rx_takes(struct ppe_lane *lane, const void *data, unsigned int len);
void qcom_ppe_rx(struct ppe_lane *lane, int way, struct xdp_frame **frames, int n);
#else
static inline struct ppe_lane *qcom_ppe_rx_find(const struct net_device *dev)
{
	return NULL;
}

static inline int qcom_ppe_rx_takes(struct ppe_lane *lane, const void *data,
				    unsigned int len)
{
	return 0;
}

static inline void qcom_ppe_rx(struct ppe_lane *lane, int way,
			       struct xdp_frame **frames, int n)
{
}
#endif

#endif /* __LINUX_SOC_QCOM_PPE_H */
