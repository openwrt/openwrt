// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Core serdev MFD driver for the Weltrend WT69P3 System Management MCU.
 *
 * Runtime communication runs over UART at 115200 8N1 using 7-byte
 * request/event frames (0xfa ... 0xfb) and 13-byte RTC read replies.
 *
 * Firmware updates (In-System Programming, WT6701-compatible) are handled
 * separately over I2C bus 0 at 7-bit slave address 0x13 using 4/5-byte ISP
 * control packets (Enable ISP: 00 41 81 c0, Set ISP: 00 40 93 c0 00,
 * Erase: 00 40 91 c0, Program/Finish: 00 40 90 c0, Read: 00 40 88 e0 01)
 * flashing a 7680-byte (0x1e00) 8051 image (preceded by a 128-byte KingsuP
 * header in vendor uP.bin images).
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/ethtool.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/mfd/core.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/property.h>
#include <linux/reboot.h>
#include <linux/rtnetlink.h>
#include <linux/serdev.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "wt69p3.h"

#define WT69P3_DEFAULT_POWER_OFF_DELAY_SEC	20 /* 0x14 */
#define WT69P3_DEFAULT_REBOOT_DELAY_SEC		10 /* 0x0a */

#define WT69P3_MAX_RX				16

/* Core-only system commands (group 0x03) */
#define WT69P3_SYS_READY			0x01
#define WT69P3_SYS_APR				0x02
#define WT69P3_SYS_POWER			0x03
#define WT69P3_SYS_MCU_VER			0x05
#define WT69P3_SYS_WOL				0x0a
#define WT69P3_SYS_PHY				0x0c

/* Auto-Power-Recovery (APR) subcommands (group 0x03, cmd 0x02) */
#define WT69P3_APR_DISABLE			0x00
#define WT69P3_APR_ENABLE			0x01
#define WT69P3_APR_STATUS			0x02

/* Power subcommands (group 0x03, cmd 0x03) */
#define WT69P3_POWER_OFF			0x01
#define WT69P3_POWER_REBOOT			0x02

struct wt69p3 {
	struct serdev_device *serdev;
	const struct wt69p3_chip_info *info;
	struct mutex cmd_lock;
	struct notifier_block netdev_nb;
	struct atomic_notifier_head evt_nh;
	spinlock_t rx_lock;
	struct completion rx_done;
	u8 rx_buf[WT69P3_MAX_RX];
	size_t rx_len;
	bool rx_waiting;
	bool wol_enabled;
};

static u8 power_off_delay_sec = WT69P3_DEFAULT_POWER_OFF_DELAY_SEC;
module_param(power_off_delay_sec, byte, 0644);
MODULE_PARM_DESC(power_off_delay_sec,
		 "Hardware power-off countdown delay in seconds (0-255, default 20)");

static u8 reboot_delay_sec = WT69P3_DEFAULT_REBOOT_DELAY_SEC;
module_param(reboot_delay_sec, byte, 0644);
MODULE_PARM_DESC(reboot_delay_sec,
		 "Hardware reboot countdown delay in seconds (0-255, default 10; ignored on WT6703F which power-cycles after ~2s)");

int wt69p3_register_notifier(struct wt69p3 *mcu, struct notifier_block *nb)
{
	return atomic_notifier_chain_register(&mcu->evt_nh, nb);
}
EXPORT_SYMBOL_GPL(wt69p3_register_notifier);

int wt69p3_unregister_notifier(struct wt69p3 *mcu, struct notifier_block *nb)
{
	return atomic_notifier_chain_unregister(&mcu->evt_nh, nb);
}
EXPORT_SYMBOL_GPL(wt69p3_unregister_notifier);

static void wt69p3_process_frame(struct wt69p3 *mcu, size_t expected_len)
{
	struct device *dev = &mcu->serdev->dev;
	u8 event = mcu->rx_buf[1];

	if (mcu->rx_buf[expected_len - 1] != WT69P3_FRAME_END) {
		dev_dbg(dev, "RX framing error: %*ph\n",
			(int)mcu->rx_len, mcu->rx_buf);
		mcu->rx_len = 0;
		return;
	}

	dev_dbg(dev, "RX (%zu): %*ph\n", expected_len,
		(int)expected_len, mcu->rx_buf);

	switch (event) {
	case WT69P3_EVT_RTC_ALARM:
	case WT69P3_EVT_PWR_BTN:
	case WT69P3_EVT_RST_BTN:
		mcu->rx_len = 0;
		atomic_notifier_call_chain(&mcu->evt_nh, event, NULL);
		break;
	default:
		if (mcu->rx_waiting)
			complete(&mcu->rx_done);
		else
			mcu->rx_len = 0;
		break;
	}
}

static size_t wt69p3_receive_buf(struct serdev_device *serdev, const u8 *buf,
				 size_t count)
{
	struct wt69p3 *mcu = serdev_device_get_drvdata(serdev);
	size_t i, expected_len;

	guard(spinlock_irqsave)(&mcu->rx_lock);

	for (i = 0; i < count; i++) {
		if (completion_done(&mcu->rx_done))
			break;

		if (mcu->rx_len == 0 && buf[i] != WT69P3_FRAME_START)
			continue;

		if (mcu->rx_len < WT69P3_MAX_RX)
			mcu->rx_buf[mcu->rx_len++] = buf[i];

		if (mcu->rx_len < 4)
			continue;

		if (mcu->rx_buf[1] == WT69P3_GRP_RTC &&
		    mcu->rx_buf[2] == WT69P3_RTC_READ &&
		    mcu->rx_buf[3] == WT69P3_RTC_DIR_READ)
			expected_len = WT69P3_RTC_READ_REPLY_LEN;
		else
			expected_len = WT69P3_CMD_LEN;

		if (mcu->rx_len == expected_len)
			wt69p3_process_frame(mcu, expected_len);
	}

	return count;
}

static void wt69p3_serdev_close(void *data)
{
	serdev_device_close(data);
}

static const struct serdev_device_ops wt69p3_serdev_ops = {
	.receive_buf = wt69p3_receive_buf,
};

static int __wt69p3_query_cmd(struct wt69p3 *mcu, const u8 *cmd,
			      size_t len, u8 *reply, size_t reply_max)
{
	unsigned long timeout;
	int ret;

	lockdep_assert_held(&mcu->cmd_lock);

	scoped_guard(spinlock_irqsave, &mcu->rx_lock) {
		mcu->rx_len = 0;
		mcu->rx_waiting = true;
		reinit_completion(&mcu->rx_done);
	}

	dev_dbg(&mcu->serdev->dev, "TX (%zu): %*ph\n", len, (int)len, cmd);
	ret = serdev_device_write_buf(mcu->serdev, cmd, len);
	if (ret < 0) {
		scoped_guard(spinlock_irqsave, &mcu->rx_lock) {
			mcu->rx_waiting = false;
			mcu->rx_len = 0;
			reinit_completion(&mcu->rx_done);
		}
		return ret;
	}
	serdev_device_wait_until_sent(mcu->serdev, msecs_to_jiffies(100));

	timeout = wait_for_completion_timeout(&mcu->rx_done,
					      msecs_to_jiffies(300));

	guard(spinlock_irqsave)(&mcu->rx_lock);
	mcu->rx_waiting = false;
	if (!timeout) {
		mcu->rx_len = 0;
		reinit_completion(&mcu->rx_done);
		return -ETIMEDOUT;
	}

	ret = min(mcu->rx_len, reply_max);
	memcpy(reply, mcu->rx_buf, ret);
	mcu->rx_len = 0;
	reinit_completion(&mcu->rx_done);

	return ret;
}

static int __wt69p3_query_cmd_retry(struct wt69p3 *mcu, const u8 *cmd,
				    size_t len, u8 *reply, size_t reply_max,
				    bool expect_ack)
{
	int ret, attempt;

	lockdep_assert_held(&mcu->cmd_lock);

	for (attempt = 0; attempt < 3; attempt++) {
		ret = __wt69p3_query_cmd(mcu, cmd, len, reply, reply_max);
		if (ret == -ETIMEDOUT)
			continue;
		if (ret == WT69P3_CMD_LEN &&
		    reply[5] == WT69P3_ERR_UNSUPPORTED)
			return -EOPNOTSUPP;
		if (expect_ack) {
			if (ret == WT69P3_CMD_LEN &&
			    reply[0] == WT69P3_FRAME_START &&
			    reply[1] == WT69P3_CMD_ACK &&
			    reply[6] == WT69P3_FRAME_END)
				return 0;
			ret = -EIO;
			continue;
		}
		if (ret >= 3 && (reply[1] != cmd[1] || reply[2] != cmd[2])) {
			dev_dbg(&mcu->serdev->dev,
				"RX mismatch (%*ph), retrying\n", ret, reply);
			ret = -EIO;
			continue;
		}
		break;
	}

	return ret;
}

int wt69p3_query_cmd(struct wt69p3 *mcu, const u8 *cmd,
		     size_t len, u8 *reply, size_t reply_max)
{
	guard(mutex)(&mcu->cmd_lock);
	return __wt69p3_query_cmd_retry(mcu, cmd, len, reply, reply_max, false);
}
EXPORT_SYMBOL_GPL(wt69p3_query_cmd);

int wt69p3_write_cmd(struct wt69p3 *mcu, const u8 *cmd, size_t len)
{
	u8 reply[WT69P3_CMD_LEN];

	guard(mutex)(&mcu->cmd_lock);
	return __wt69p3_query_cmd_retry(mcu, cmd, len, reply, sizeof(reply),
					true);
}
EXPORT_SYMBOL_GPL(wt69p3_write_cmd);

int wt69p3_rtc_write_regs(struct wt69p3 *mcu,
			  const struct wt69p3_reg_val *fields, size_t count)
{
	u8 reply[WT69P3_CMD_LEN];
	size_t i;
	int ret;

	guard(mutex)(&mcu->cmd_lock);
	for (i = 0; i < count; i++) {
		u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_RTC,
						    fields[i].reg,
						    WT69P3_RTC_DIR_WRITE,
						    0x01, fields[i].val);

		ret = __wt69p3_query_cmd_retry(mcu, cmd, sizeof(cmd),
					       reply, sizeof(reply), true);
		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(wt69p3_rtc_write_regs);

int wt69p3_rtc_read_regs(struct wt69p3 *mcu,
			 struct wt69p3_reg_val *fields, size_t count)
{
	u8 reply[WT69P3_CMD_LEN];
	size_t i;
	int ret;

	guard(mutex)(&mcu->cmd_lock);
	for (i = 0; i < count; i++) {
		u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_RTC,
						    fields[i].reg,
						    WT69P3_RTC_DIR_READ,
						    0x01, 0x00);

		ret = __wt69p3_query_cmd_retry(mcu, cmd, sizeof(cmd),
					       reply, sizeof(reply), false);
		if (ret < WT69P3_CMD_LEN)
			return ret < 0 ? ret : -EIO;

		if (reply[0] != WT69P3_FRAME_START ||
		    reply[1] != WT69P3_GRP_RTC ||
		    reply[2] != fields[i].reg ||
		    reply[3] != WT69P3_RTC_DIR_READ ||
		    reply[6] != WT69P3_FRAME_END)
			return -EIO;

		fields[i].val = reply[5];
	}

	return 0;
}
EXPORT_SYMBOL_GPL(wt69p3_rtc_read_regs);

static int wt69p3_send_cmd(struct wt69p3 *mcu, const u8 *cmd, size_t len)
{
	int ret;

	dev_dbg(&mcu->serdev->dev, "TX (%zu): %*ph\n", len, (int)len, cmd);
	guard(mutex)(&mcu->cmd_lock);
	ret = serdev_device_write_buf(mcu->serdev, cmd, len);
	serdev_device_wait_until_sent(mcu->serdev, msecs_to_jiffies(100));

	return ret < 0 ? ret : 0;
}

static int wt69p3_set_wol(struct wt69p3 *mcu, bool enable)
{
	u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS, WT69P3_SYS_WOL,
					    enable ? 0x01 : 0x00, 0x00, 0x00);

	return wt69p3_write_cmd(mcu, cmd, sizeof(cmd));
}

static int wt69p3_set_phy(struct wt69p3 *mcu, bool enable)
{
	u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS, WT69P3_SYS_PHY,
					    enable ? 0x01 : 0x00, 0x00, 0x00);

	return wt69p3_write_cmd(mcu, cmd, sizeof(cmd));
}

static void wt69p3_update_eth_wol(struct wt69p3 *mcu, struct net_device *ndev)
{
	struct ethtool_wolinfo wol = { .cmd = ETHTOOL_GWOL };

	ASSERT_RTNL();

	if (ndev->ethtool_ops && ndev->ethtool_ops->get_wol) {
		ndev->ethtool_ops->get_wol(ndev, &wol);
		if (wol.supported)
			mcu->wol_enabled = !!wol.wolopts;
	}
}

static int wt69p3_netdev_notify(struct notifier_block *nb,
				unsigned long event, void *ptr)
{
	struct wt69p3 *mcu = container_of(nb, struct wt69p3, netdev_nb);
	struct net_device *ndev = netdev_notifier_info_to_dev(ptr);
	struct device_node *np __free(device_node) =
		of_parse_phandle(mcu->serdev->dev.of_node, "ethernet", 0);

	if (!np || (!device_match_of_node(&ndev->dev, np) &&
		    (!ndev->dev.parent ||
		     !device_match_of_node(ndev->dev.parent, np))))
		return NOTIFY_DONE;

	switch (event) {
	case NETDEV_UP:
	case NETDEV_CHANGE:
	case NETDEV_GOING_DOWN:
		wt69p3_update_eth_wol(mcu, ndev);
		break;
	}

	return NOTIFY_DONE;
}

static int wt69p3_power_off_prepare(struct sys_off_data *data)
{
	struct wt69p3 *mcu = data->cb_data;
	struct device_node *np __free(device_node) =
		of_parse_phandle(mcu->serdev->dev.of_node, "ethernet", 0);
	struct net_device *ndev;

	if (np) {
		ndev = of_find_net_device_by_node(np);
		if (ndev) {
			rtnl_lock();
			wt69p3_update_eth_wol(mcu, ndev);
			rtnl_unlock();
			dev_put(ndev);
		}
	}

	wt69p3_set_wol(mcu, mcu->wol_enabled);
	wt69p3_set_phy(mcu, mcu->wol_enabled);

	return NOTIFY_DONE;
}

static int wt69p3_power_off(struct sys_off_data *data)
{
	struct wt69p3 *mcu = data->cb_data;
	const u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS,
						  WT69P3_SYS_POWER,
						  WT69P3_POWER_OFF, 0x01,
						  power_off_delay_sec);
	int ret;

	ret = wt69p3_send_cmd(mcu, cmd, sizeof(cmd));
	if (ret)
		return notifier_from_errno(ret);

	return NOTIFY_DONE;
}

static int wt69p3_restart_prepare(struct sys_off_data *data)
{
	struct wt69p3 *mcu = data->cb_data;
	/*
	 * Note: WT6703F (Gen2) ignores the delay byte and cuts/cycles power
	 * after ~2 seconds, preempting the kernel's software reboot.
	 */
	const u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS,
						  WT69P3_SYS_POWER,
						  WT69P3_POWER_REBOOT, 0x01,
						  reboot_delay_sec);
	int ret;

	ret = wt69p3_send_cmd(mcu, cmd, sizeof(cmd));
	if (ret)
		return notifier_from_errno(ret);

	return NOTIFY_DONE;
}

static int wt69p3_get_mcu_ver(struct wt69p3 *mcu, u8 *ver)
{
	static const u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS,
							 WT69P3_SYS_MCU_VER,
							 0x00, 0x00, 0x00);
	u8 reply[WT69P3_CMD_LEN];
	int ret;

	ret = wt69p3_query_cmd(mcu, cmd, sizeof(cmd), reply, sizeof(reply));
	if (ret < WT69P3_CMD_LEN)
		return ret < 0 ? ret : -EIO;

	if (reply[0] != WT69P3_FRAME_START ||
	    reply[1] != WT69P3_GRP_SYS ||
	    reply[2] != WT69P3_SYS_MCU_VER ||
	    reply[3] != 0x00 ||
	    reply[4] != 0x01 ||
	    reply[WT69P3_CMD_LEN - 1] != WT69P3_FRAME_END)
		return -EIO;

	*ver = reply[5] & GENMASK(5, 0);

	return 0;
}

static ssize_t fw_version_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct wt69p3 *mcu = dev_get_drvdata(dev);
	u8 ver;
	int ret;

	ret = wt69p3_get_mcu_ver(mcu, &ver);
	if (ret)
		return ret;

	return sysfs_emit(buf, "1.%.2d\n", ver);
}
static DEVICE_ATTR_RO(fw_version);

static ssize_t power_recovery_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct wt69p3 *mcu = dev_get_drvdata(dev);
	static const u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS,
							 WT69P3_SYS_APR,
							 WT69P3_APR_STATUS,
							 0x00, 0x00);
	u8 reply[WT69P3_CMD_LEN];
	int ret;

	ret = wt69p3_query_cmd(mcu, cmd, sizeof(cmd), reply, sizeof(reply));
	if (ret < WT69P3_CMD_LEN)
		return ret < 0 ? ret : -EIO;

	if (reply[0] != WT69P3_FRAME_START ||
	    reply[1] != WT69P3_GRP_SYS ||
	    reply[2] != WT69P3_SYS_APR ||
	    reply[3] != WT69P3_APR_STATUS ||
	    reply[6] != WT69P3_FRAME_END)
		return -EIO;

	return sysfs_emit(buf, "%u\n", !!(reply[5] & 0x80));
}

static ssize_t power_recovery_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct wt69p3 *mcu = dev_get_drvdata(dev);
	u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS, WT69P3_SYS_APR,
					    0x00, 0x00, 0x00);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	cmd[3] = enable ? WT69P3_APR_ENABLE : WT69P3_APR_DISABLE;

	ret = wt69p3_write_cmd(mcu, cmd, sizeof(cmd));
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(power_recovery);

static struct attribute *wt69p3_attrs[] = {
	&dev_attr_fw_version.attr,
	&dev_attr_power_recovery.attr,
	NULL,
};
ATTRIBUTE_GROUPS(wt69p3);

static void wt69p3_unregister_netdev_notifier(void *data)
{
	unregister_netdevice_notifier(data);
}

static const struct mfd_cell wt69p3_cells[] = {
	{
		.name = "wt69p3-hwmon",
		.of_compatible = "weltrend,wt69p3-hwmon",
	},
	{
		.name = "wt69p3-rtc",
		.of_compatible = "weltrend,wt69p3-rtc",
	},
	{
		.name = "wt69p3-leds",
		.of_compatible = "weltrend,wt69p3-leds",
	},
};

static const struct mfd_cell wt6703f_cells[] = {
	{
		.name = "wt69p3-hwmon",
		.of_compatible = "weltrend,wt6703f-hwmon",
	},
	{
		.name = "wt69p3-rtc",
		.of_compatible = "weltrend,wt69p3-rtc",
	},
	{
		.name = "wt69p3-leds",
		.of_compatible = "weltrend,wt6703f-leds",
	},
};

struct wt69p3_chip_info {
	enum wt69p3_chip_type type;
	u32 default_baud;
	const struct mfd_cell *cells;
	size_t num_cells;
};

static const struct wt69p3_chip_info wt69p3_info = {
	.type = WT69P3_CHIP_WT69P3,
	.default_baud = 115200,
	.cells = wt69p3_cells,
	.num_cells = ARRAY_SIZE(wt69p3_cells),
};

static const struct wt69p3_chip_info wt6703f_info = {
	.type = WT69P3_CHIP_WT6703F,
	.default_baud = 19200,
	.cells = wt6703f_cells,
	.num_cells = ARRAY_SIZE(wt6703f_cells),
};

static const struct of_device_id wt69p3_of_match[] = {
	{ .compatible = "weltrend,wt69p3", .data = &wt69p3_info },
	{ .compatible = "weltrend,wt6703f", .data = &wt6703f_info },
	{ }
};
MODULE_DEVICE_TABLE(of, wt69p3_of_match);

static int wt69p3_probe(struct serdev_device *serdev)
{
	static const u8 ready_cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_SYS,
							       WT69P3_SYS_READY,
							       0x00, 0x00, 0x00);
	struct device *dev = &serdev->dev;
	const struct wt69p3_chip_info *info = device_get_match_data(dev);
	u32 baud;
	struct wt69p3 *mcu;
	int ret;

	if (!info)
		info = &wt69p3_info;

	baud = info->default_baud;

	mcu = devm_kzalloc(dev, sizeof(*mcu), GFP_KERNEL);
	if (!mcu)
		return -ENOMEM;

	mcu->serdev = serdev;
	mcu->info = info;
	ret = devm_mutex_init(dev, &mcu->cmd_lock);
	if (ret)
		return ret;

	ATOMIC_INIT_NOTIFIER_HEAD(&mcu->evt_nh);
	init_completion(&mcu->rx_done);
	spin_lock_init(&mcu->rx_lock);
	serdev_device_set_drvdata(serdev, mcu);
	serdev_device_set_client_ops(serdev, &wt69p3_serdev_ops);

	ret = serdev_device_open(serdev);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, wt69p3_serdev_close, serdev);
	if (ret)
		return ret;

	device_property_read_u32(dev, "current-speed", &baud);
	serdev_device_set_baudrate(serdev, baud);
	serdev_device_set_flow_control(serdev, false);
	serdev_device_set_parity(serdev, SERDEV_PARITY_NONE);

	/* Signal "OS load done" */
	wt69p3_write_cmd(mcu, ready_cmd, sizeof(ready_cmd));

	ret = devm_mfd_add_devices(dev, PLATFORM_DEVID_AUTO, info->cells,
				   info->num_cells, NULL, 0, NULL);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to add MFD child devices\n");

	mcu->netdev_nb.notifier_call = wt69p3_netdev_notify;
	ret = register_netdevice_notifier(&mcu->netdev_nb);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register netdevice notifier\n");

	ret = devm_add_action_or_reset(dev, wt69p3_unregister_netdev_notifier,
				       &mcu->netdev_nb);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to add netdevice notifier cleanup action\n");

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF_PREPARE,
					    SYS_OFF_PRIO_DEFAULT,
					    wt69p3_power_off_prepare, mcu);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register power-off prepare handler\n");

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF,
					    SYS_OFF_PRIO_DEFAULT,
					    wt69p3_power_off, mcu);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register power-off handler\n");

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_RESTART_PREPARE,
					    SYS_OFF_PRIO_DEFAULT,
					    wt69p3_restart_prepare, mcu);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register restart handler\n");

	return 0;
}

static struct serdev_device_driver wt69p3_driver = {
	.probe = wt69p3_probe,
	.driver = {
		.name = "wt69p3",
		.of_match_table = wt69p3_of_match,
		.dev_groups = wt69p3_groups,
	},
};
module_serdev_device_driver(wt69p3_driver);

MODULE_AUTHOR("Lutz Müller <github@topfrose.de>");
MODULE_DESCRIPTION("Weltrend WT69P3 System Management MCU MFD driver");
MODULE_LICENSE("GPL");
