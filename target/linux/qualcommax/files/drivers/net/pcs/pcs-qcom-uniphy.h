/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __PCS_QCOM_UNIPHY_H__
#define __PCS_QCOM_UNIPHY_H__

#include <kunit/visibility.h>

#if IS_ENABLED(CONFIG_KUNIT)
struct platform_device;
struct regmap;
struct regmap_config;

struct regmap *uniphy_regs(struct platform_device *pdev,
			   const struct regmap_config *config);
#endif

#endif
