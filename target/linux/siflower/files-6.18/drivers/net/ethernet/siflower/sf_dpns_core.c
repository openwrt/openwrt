// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS (dataplane network subsystem) driver.
 *
 * The DPNS sits between the Ethernet MACs and the host DMA: every frame of
 * the Ethernet ports passes through it, so it must be initialized before the
 * MACs are opened. Without offloaded flows all traffic is handed to the
 * host; flowtable offload (sf_dpns_nat.c) lets the NPU forward NAT-ed
 * connections by itself.
 */
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reset.h>

#include "dma.h"
#include "dpns.h"

static int dpns_get_dma(struct dpns_priv *priv)
{
	struct platform_device *pdev;
	struct device_node *np;

	np = of_parse_phandle(priv->dev->of_node, "siflower,edma", 0);
	if (!np)
		return dev_err_probe(priv->dev, -ENODEV, "no siflower,edma\n");
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;

	priv->dma = platform_get_drvdata(pdev);
	if (!priv->dma) {
		put_device(&pdev->dev);
		return -EPROBE_DEFER;
	}

	/* the DMA driver must outlive us: we use its port to netdev map */
	if (!device_link_add(priv->dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		put_device(&pdev->dev);
		return dev_err_probe(priv->dev, -EINVAL, "failed to link to the DMA\n");
	}
	put_device(&pdev->dev);

	return 0;
}

static void dpns_hw_stop(struct dpns_priv *priv)
{
	reset_control_assert(priv->npu2ddr_rst);
	reset_control_assert(priv->npu_rst);
}

static int dpns_hw_start(struct dpns_priv *priv)
{
	int ret;

	ret = reset_control_assert(priv->npu_rst);
	if (!ret)
		ret = reset_control_deassert(priv->npu_rst);
	if (!ret)
		ret = reset_control_deassert(priv->npu2ddr_rst);
	if (ret)
		return dev_err_probe(priv->dev, ret, "failed to release resets\n");

	ret = dpns_se_init(priv);
	if (ret) {
		dev_err(priv->dev, "failed to initialize the search engine: %d\n", ret);
		goto err;
	}

	ret = dpns_tmu_init(priv);
	if (ret) {
		dev_err(priv->dev, "failed to initialize the TMU: %d\n", ret);
		goto err;
	}

	return 0;
err:
	dpns_hw_stop(priv);
	return ret;
}

static int dpns_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dpns_priv *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;
	spin_lock_init(&priv->table_lock);
	ret = devm_mutex_init(dev, &priv->mib_lock);
	if (ret)
		return ret;
	ret = devm_mutex_init(dev, &priv->dbg_lock);
	if (ret)
		return ret;

	priv->ioaddr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->ioaddr))
		return PTR_ERR(priv->ioaddr);

	priv->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(priv->clk))
		return dev_err_probe(dev, PTR_ERR(priv->clk), "failed to get clock\n");

	priv->npu_rst = devm_reset_control_get_exclusive(dev, "npu");
	if (IS_ERR(priv->npu_rst))
		return dev_err_probe(dev, PTR_ERR(priv->npu_rst),
				     "failed to get npu reset\n");

	priv->npu2ddr_rst = devm_reset_control_get_exclusive(dev, "npu2ddr");
	if (IS_ERR(priv->npu2ddr_rst))
		return dev_err_probe(dev, PTR_ERR(priv->npu2ddr_rst),
				     "failed to get npu2ddr reset\n");

	ret = dpns_get_dma(priv);
	if (ret)
		return ret;

	ret = dpns_hw_start(priv);
	if (ret)
		return ret;

	ret = dpns_l2_init(priv);
	if (ret)
		goto err_hw;

	ret = dpns_ports_init(priv);
	if (ret)
		goto err_hw;

	ret = dpns_nat_init(priv);
	if (ret)
		goto err_ports;

	ret = dpns_br_init(priv);
	if (ret)
		goto err_nat;

	ret = dpns_acl_init(priv);
	if (ret)
		goto err_br;

	dpns_debugfs_init(priv);
	platform_set_drvdata(pdev, priv);

	return 0;

err_br:
	dpns_br_exit(priv);
err_nat:
	dpns_nat_exit(priv);
err_ports:
	dpns_ports_exit(priv);
err_hw:
	dpns_hw_stop(priv);
	return ret;
}

static void dpns_remove(struct platform_device *pdev)
{
	struct dpns_priv *priv = platform_get_drvdata(pdev);

	dpns_debugfs_exit(priv);
	dpns_acl_exit(priv);
	dpns_br_exit(priv);
	dpns_nat_exit(priv);
	dpns_ports_exit(priv);
	dpns_l2_exit(priv);
	dpns_hw_stop(priv);
}

static const struct of_device_id dpns_match[] = {
	{ .compatible = "siflower,sf21-dpns" },
	{ }
};
MODULE_DEVICE_TABLE(of, dpns_match);

static struct platform_driver dpns_driver = {
	.probe	= dpns_probe,
	.remove = dpns_remove,
	.driver	= {
		.name		= "sf_dpns",
		.of_match_table	= dpns_match,
	},
};
module_platform_driver(dpns_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Qingfang Deng <qingfang.deng@siflower.com.cn>");
MODULE_AUTHOR("Mateusz Trzesiński <matjss3346@gmail.com>");
MODULE_DESCRIPTION("Siflower SF21 DPNS (NPU) driver");
