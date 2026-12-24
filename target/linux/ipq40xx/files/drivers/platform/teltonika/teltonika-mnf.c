// SPDX-License-Identifier: GPL-2.0-only
/*
 * Teltonika MNF device tree fixup
 *
 * Teltonika devices share one device tree between hardware revisions and
 * tag the nodes that only exist on some of them:
 *
 *   tlt-mnf,hwver = <min max [min max ...]>;
 *	enabled if the hardware version is within one of the ranges
 *   tlt-mnf,device = "pattern" [, ...];
 *	enabled if the device code matches one of the patterns, where '*'
 *	matches any single character
 *   tlt-mnf,branch = "name" [, ...];
 *	enabled if one of the names is part of the hardware branch
 *   tlt-mnf,incompatible_branch = "name" [, ...];
 *	disabled if one of the names is part of the hardware branch
 *
 * The vendor bootloader passes the manufacturing data on the kernel command
 * line (hwver=, is_full_hwver=, device=, hwbranch=). Nodes that don't match
 * get status = "disabled" before platform devices are created, so their
 * drivers never see them.
 */

#define pr_fmt(fmt) "teltonika-mnf: " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

static char mnf_device[32] __initdata;
static char mnf_branch[32] __initdata;
static int mnf_hwver __initdata = -1;
static bool mnf_hwver_full __initdata;

static int __init mnf_device_setup(char *str)
{
	strscpy(mnf_device, str, sizeof(mnf_device));
	return 1;
}
__setup("device=", mnf_device_setup);

static int __init mnf_branch_setup(char *str)
{
	strscpy(mnf_branch, str, sizeof(mnf_branch));
	return 1;
}
__setup("hwbranch=", mnf_branch_setup);

static int __init mnf_hwver_setup(char *str)
{
	if (kstrtoint(str, 10, &mnf_hwver))
		mnf_hwver = -1;
	return 1;
}
__setup("hwver=", mnf_hwver_setup);

static int __init mnf_hwver_full_setup(char *str)
{
	mnf_hwver_full = str[0] && str[0] != '0';
	return 1;
}
__setup("is_full_hwver=", mnf_hwver_full_setup);

/*
 * The bootloader passes either the full version (e.g. 1300) or only the
 * major part (e.g. 13), the latter is scaled up. Without hwver= on the
 * command line the board is treated as version 0, i.e. the original
 * hardware, so nodes for the original layout stay enabled.
 */
static int __init mnf_full_hwver(void)
{
	int hwver = mnf_hwver;

	if (hwver < 0)
		return 0;
	if (mnf_hwver_full || !hwver)
		return hwver;
	if (hwver > 99)
		hwver /= 100;

	return hwver * 100;
}

static bool __init mnf_pattern_match(const char *pattern, const char *value)
{
	for (; *pattern && *value; pattern++, value++)
		if (*pattern != '*' && *pattern != *value)
			return false;

	return !*pattern && !*value;
}

static bool __init mnf_strings_match(struct device_node *np, const char *prop,
				     const char *value, bool substring,
				     bool invert)
{
	const char *entry;
	bool match = false;
	int count, i;

	count = of_property_count_strings(np, prop);
	if (count == -EINVAL)
		return true;
	if (count <= 0 || !value)
		return invert;

	for (i = 0; i < count; i++) {
		if (of_property_read_string_index(np, prop, i, &entry))
			return false;

		if (substring ? !!strstr(value, entry) :
				mnf_pattern_match(entry, value)) {
			match = true;
			break;
		}
	}

	return match != invert;
}

static bool __init mnf_hwver_match(struct device_node *np, u32 hwver)
{
	u32 min, max;
	int count, i;

	count = of_property_count_u32_elems(np, "tlt-mnf,hwver");
	if (count == -EINVAL)
		return true;
	if (count <= 0 || count % 2)
		return false;

	for (i = 0; i < count; i += 2) {
		if (of_property_read_u32_index(np, "tlt-mnf,hwver", i, &min) ||
		    of_property_read_u32_index(np, "tlt-mnf,hwver", i + 1, &max))
			return false;

		if (min <= hwver && hwver <= max)
			return true;
	}

	return false;
}

static bool __init mnf_node_tagged(struct device_node *np)
{
	return of_property_present(np, "tlt-mnf,hwver") ||
	       of_property_present(np, "tlt-mnf,device") ||
	       of_property_present(np, "tlt-mnf,branch") ||
	       of_property_present(np, "tlt-mnf,incompatible_branch");
}

static bool __init mnf_node_match(struct device_node *np, u32 hwver)
{
	const char *device = mnf_device[0] ? mnf_device : NULL;
	const char *branch = mnf_branch[0] ? mnf_branch : NULL;

	return mnf_strings_match(np, "tlt-mnf,device", device, false, false) &&
	       mnf_strings_match(np, "tlt-mnf,branch", branch, true, false) &&
	       mnf_strings_match(np, "tlt-mnf,incompatible_branch", branch,
				 true, true) &&
	       mnf_hwver_match(np, hwver);
}

static int __init mnf_node_disable(struct device_node *np)
{
	struct property *prop;
	int ret;

	prop = kzalloc(sizeof(*prop), GFP_KERNEL);
	if (!prop)
		return -ENOMEM;

	prop->name = kstrdup("status", GFP_KERNEL);
	prop->value = kstrdup("disabled", GFP_KERNEL);
	prop->length = sizeof("disabled");
	if (!prop->name || !prop->value) {
		ret = -ENOMEM;
		goto err;
	}

	ret = of_update_property(np, prop);
	if (ret)
		goto err;

	return 0;

err:
	kfree(prop->name);
	kfree(prop->value);
	kfree(prop);
	return ret;
}

static int __init mnf_dt_fixup(void)
{
	unsigned int tagged = 0, disabled = 0;
	struct device_node *np;
	u32 hwver;
	int ret;

	hwver = mnf_full_hwver();

	for_each_of_allnodes(np) {
		if (!mnf_node_tagged(np))
			continue;

		tagged++;
		if (mnf_node_match(np, hwver))
			continue;

		ret = mnf_node_disable(np);
		if (ret) {
			pr_warn("failed to disable %pOF: %d\n", np, ret);
			continue;
		}

		pr_debug("disabled %pOF\n", np);
		disabled++;
	}

	if (tagged)
		pr_info("hwver %u: disabled %u of %u tagged nodes\n", hwver,
			disabled, tagged);

	return 0;
}
/* platform devices are created at arch_initcall_sync */
postcore_initcall(mnf_dt_fixup);
