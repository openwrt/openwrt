// SPDX-License-Identifier: GPL-2.0-or-later
/* avm_fon - module entry: registers the loader and the PCM platform drivers */
#include <linux/module.h>
#include <linux/platform_device.h>

#include "avm_fon.h"

static struct platform_driver * const drivers[] = {
	&avm_sc14441_driver,
	&avm_fon_pcm_driver,
};

static int __init avm_fon_init(void)
{
	return platform_register_drivers(drivers, ARRAY_SIZE(drivers));
}
module_init(avm_fon_init);

static void __exit avm_fon_exit(void)
{
	platform_unregister_drivers(drivers, ARRAY_SIZE(drivers));
}
module_exit(avm_fon_exit);

MODULE_DESCRIPTION("AVM FRITZ!Box Fon WLAN 7360 SL analog telephone port");
MODULE_AUTHOR("Matthias P. Walther <matthiaspeterw@aol.com>");
MODULE_LICENSE("GPL");
