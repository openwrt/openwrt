/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_LEDS_IPQ_H
#define _LINUX_LEDS_IPQ_H

#include <linux/types.h>

struct device;

/* A provider serves all routable outputs of the linked LED controller. */
struct ipq_ledc_provider_ops {
	const char *trigger;
	struct device *(*get_device)(void *data, u32 port);
	/*
	 * Return a selector or a negative errno. A check may reuse an
	 * exclusively owned current selector. A claim follows its release.
	 * select() and release() must be IRQ-safe.
	 */
	int (*select)(void *data, u32 port, unsigned long rules,
		      int current_selector, bool claim);
	void (*release)(void *data, u32 selector);
};

int devm_ipq_ledc_register_provider(struct device *dev,
				    const struct ipq_ledc_provider_ops *ops,
				    void *data);

#endif
