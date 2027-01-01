/*   SPDX-License-Identifier: GPL-2.0-only
 *
 *   Copyright (C) 2009-2015 John Crispin <blogic@openwrt.org>
 *   Copyright (C) 2009-2015 Felix Fietkau <nbd@nbd.name>
 *   Copyright (C) 2013-2015 Michael Lee <igvtee@gmail.com>
 */

#ifndef FE_ETHTOOL_H
#define FE_ETHTOOL_H

#include <linux/ethtool.h>

void fe_set_ethtool_ops(struct net_device *netdev);

#endif /* FE_ETHTOOL_H */
