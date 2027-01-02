// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * Qualcomm IPQ807x Ethernet driver: one driver for the PPE and its EDMA,
 * with one network device per front-panel port.
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/compiler.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/workqueue.h>
#include <net/devlink.h>

#include "edma.h"
#include "ppe.h"

/*
 * PPE registers, then the EDMA block at EDMA_BASE_OFFSET; see the "reg"
 * of the ethernet-switch node.
 */
#define PPE_REG_SPACE_SIZE	0xbb0000

static const struct regmap_config ppe_regmap_cfg = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = PPE_REG_SPACE_SIZE - 4,
};

static void ppe_clk_disable(struct ppe_device *ppe_dev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++)
		if (ppe_dev->ports[i] && ppe_dev->ports[i]->rst)
			ppe_port_clk_disable(ppe_dev->ports[i]);

	clk_bulk_disable_unprepare(ppe_dev->num_clks, ppe_dev->clks);
}

/*
 * Turn on the clocks of the PPE and of every port the board has, then pull
 * the whole PPE through reset. The clocks are on before the reset, as they
 * were with qca_ppe.
 */
static int ppe_clk_reset(struct ppe_device *ppe_dev)
{
	struct device *dev = ppe_dev->dev;
	int ret;
	int i;

	ppe_dev->num_clks = devm_clk_bulk_get_all(dev, &ppe_dev->clks);
	if (ppe_dev->num_clks < 0)
		return dev_err_probe(dev, ppe_dev->num_clks, "no PPE clocks\n");

	ppe_dev->rst = devm_reset_control_get_exclusive(dev, "ppe");
	if (IS_ERR(ppe_dev->rst))
		return dev_err_probe(dev, PTR_ERR(ppe_dev->rst),
				     "no PPE reset line\n");

	ret = clk_bulk_prepare_enable(ppe_dev->num_clks, ppe_dev->clks);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		if (!ppe_dev->ports[i])
			continue;

		ret = ppe_port_clk_enable(ppe_dev->ports[i]);
		if (ret) {
			ppe_clk_disable(ppe_dev);
			return ret;
		}
	}

	reset_control_assert(ppe_dev->rst);
	msleep(100);
	reset_control_deassert(ppe_dev->rst);
	msleep(100);

	return 0;
}

static int ppe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ppe_device *ppe_dev;
	void __iomem *base;
	int ret;

	ppe_dev = devm_kzalloc(dev, sizeof(*ppe_dev), GFP_KERNEL);
	if (!ppe_dev)
		return -ENOMEM;

	ppe_dev->dev = dev;
	ppe_dev->soc = device_get_match_data(dev);
	mutex_init(&ppe_dev->config_lock);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return dev_err_probe(dev, PTR_ERR(base),
				     "cannot map the registers\n");

	ppe_dev->regmap = devm_regmap_init_mmio(dev, base, &ppe_regmap_cfg);
	if (IS_ERR(ppe_dev->regmap))
		return dev_err_probe(dev, PTR_ERR(ppe_dev->regmap),
				     "cannot create the register map\n");

	ret = ppe_devlink_alloc(ppe_dev);
	if (ret)
		return ret;

	ret = ppe_netdev_alloc_all(ppe_dev);
	if (ret)
		goto err_devlink;

	ret = ppe_clk_reset(ppe_dev);
	if (ret)
		goto err_netdev;

	/* One RX ring, and one PPE queue to feed it, for each CPU there is */
	ppe_dev->num_rx_groups = min_t(unsigned int, num_online_cpus(),
				       ppe_dev->soc->edma_max_rx_groups);

	ppe_hw_config(ppe_dev);

	ret = edma_setup(ppe_dev);
	if (ret)
		goto err_clk;

	ret = ppe_health_create(ppe_dev);
	if (ret)
		goto err_edma;

	ret = ppe_netdev_register_all(ppe_dev);
	if (ret)
		goto err_health;

	platform_set_drvdata(pdev, ppe_dev);

	INIT_DELAYED_WORK(&ppe_dev->stats_work, ppe_stats_work);
	schedule_delayed_work(&ppe_dev->stats_work, 0);

	/*
	 * The devlink instance is registered last. An error the hardware
	 * reports before that is kept and reported now.
	 */
	edma_misc_irq_enable(ppe_dev, true);
	devlink_register(ppe_dev->devlink);
	WRITE_ONCE(ppe_dev->health_ready, true);
	schedule_work(&ppe_dev->edma.fault_work);

	return 0;

err_health:
	ppe_health_destroy(ppe_dev);
err_edma:
	edma_teardown(ppe_dev);
err_clk:
	ppe_clk_disable(ppe_dev);
err_netdev:
	ppe_netdev_destroy_all(ppe_dev);
err_devlink:
	devlink_free(ppe_dev->devlink);
	return ret;
}

static void ppe_remove(struct platform_device *pdev)
{
	struct ppe_device *ppe_dev = platform_get_drvdata(pdev);

	/*
	 * Nothing is reported once the devlink instance is unregistered.
	 * What the polls still find until they are stopped is only counted;
	 * edma_teardown() waits for the work a last time.
	 */
	WRITE_ONCE(ppe_dev->health_ready, false);
	cancel_work_sync(&ppe_dev->edma.fault_work);
	devlink_unregister(ppe_dev->devlink);
	edma_misc_irq_enable(ppe_dev, false);

	cancel_delayed_work_sync(&ppe_dev->stats_work);

	ppe_netdev_unregister_all(ppe_dev);
	edma_teardown(ppe_dev);
	ppe_health_destroy(ppe_dev);
	ppe_clk_disable(ppe_dev);
	ppe_netdev_destroy_all(ppe_dev);
	devlink_free(ppe_dev->devlink);
}

static const struct ppe_soc_data ipq8074_soc_data = {
	.num_ports		= 8,
	.num_gmacs		= 6,
	.first_xgmac_port	= 5,
	.mru_mtu_ctrl_stride	= 0x8,
	.bm_phy_end		= 13,
	.bm_internal_start	= 14,
	.bm_group_buf		= 1400,
	.bm_ceiling		= 250,
	.qm_total_buf		= 2000,
	.qm_ceiling		= 400,
	.qm_green_max		= 250,
	.psch_tdm		= &hppe_psch_tdm_data,
	.bm_tdm			= &hppe_bm_tdm_data,

	.edma_txcmpl_base	= 0x19000,
	.edma_tx_int_base	= 0x21000,
	.edma_num_txdesc_rings	= 24,
	.edma_num_txcmpl_rings	= 8,
	.edma_num_rxfill_rings	= 8,
	.edma_num_rxdesc_rings	= 16,
	.edma_max_rx_groups	= 4,
	.edma_tx_ring_first	= 10,
	.edma_tx_rings_xgmac	= 4,
	.edma_tx_rings_gmac	= 2,
	.edma_host_queue_base	= 16,
	.max_mtu		= 12262,
	.edma_tx_min_size	= 33,
	.edma_misc_int_mask	= 0x1ff,
};

static const struct of_device_id ppe_of_match[] = {
	{ .compatible = "qcom,ipq8074-ppe", .data = &ipq8074_soc_data },
	{},
};
MODULE_DEVICE_TABLE(of, ppe_of_match);

static struct platform_driver ppe_driver = {
	.driver = {
		.name = "ipq807x-eth",
		.of_match_table = ppe_of_match,
	},
	.probe = ppe_probe,
	.remove = ppe_remove,
};
module_platform_driver(ppe_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm IPQ807x Ethernet driver (PPE and EDMA)");
