/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _LINUX_MFD_WT69P3_H
#define _LINUX_MFD_WT69P3_H

#include <linux/notifier.h>
#include <linux/types.h>

enum wt69p3_chip_type {
	WT69P3_CHIP_WT69P3,
	WT69P3_CHIP_WT6703F,
};

/* Frame delimiters, lengths, and status */
#define WT69P3_FRAME_START		0xfa
#define WT69P3_FRAME_END		0xfb
#define WT69P3_CMD_LEN			7
#define WT69P3_RTC_READ_REPLY_LEN	13
#define WT69P3_CMD_ACK			0x30
#define WT69P3_ERR_UNSUPPORTED		0xfd

/* Command groups */
#define WT69P3_GRP_RTC			0x01
#define WT69P3_GRP_FAN			0x02
#define WT69P3_GRP_SYS			0x03

/* Unsolicited MCU events delivered via notifier */
#define WT69P3_EVT_RTC_ALARM		0x20
#define WT69P3_EVT_PWR_BTN		0x21
#define WT69P3_EVT_RST_BTN		0x23

/* RTC commands (group 0x01) */
#define WT69P3_RTC_THSEC		0x00
#define WT69P3_RTC_SEC			0x01
#define WT69P3_RTC_MIN			0x02
#define WT69P3_RTC_HOUR			0x03
#define WT69P3_RTC_WDAY			0x04
#define WT69P3_RTC_MDAY			0x05
#define WT69P3_RTC_MON			0x06
#define WT69P3_RTC_YEAR			0x07
#define WT69P3_RTC_READ			0x08

/* RTC alarm commands (group 0x01) */
#define WT69P3_RTC_ALARM_MON		0x0a
#define WT69P3_RTC_ALARM_MDAY		0x0b
#define WT69P3_RTC_ALARM_HOUR		0x0c
#define WT69P3_RTC_ALARM_MIN		0x0d
#define WT69P3_RTC_ALARM_SEC		0x0e
#define WT69P3_RTC_ALARM_FLAG		0x0f
#define WT69P3_RTC_ALARM_EN		0x10

/* RTC access directions */
#define WT69P3_RTC_DIR_READ		0x01
#define WT69P3_RTC_DIR_WRITE		0x02

/* Fan commands (group 0x02, WT6703F) */
#define WT69P3_FAN_SET_PWM		0x00
#define WT69P3_FAN_GET_TACH		0x01

/* Shared system commands (group 0x03) */
#define WT69P3_SYS_TEMP			0x08

/* Power LED command, modes, and colors */
#define WT69P3_CMD_PWR_LED		0x26
#define WT69P3_CMD_PWM_SPEED		0x27

#define WT69P3_LED_MODE_OFF		0x00
#define WT69P3_LED_MODE_ON		0x01
#define WT69P3_LED_MODE_BLINK		0x02
#define WT69P3_LED_MODE_BREATH		0x04

#define WT69P3_LED_BLUE			0x00
#define WT69P3_LED_YELLOW		0x01
#define WT69P3_LED_RED			0x02
#define WT69P3_LED_MAX			3

#define WT69P3_CMD(grp, cmd, a1, a2, a3) \
	{ WT69P3_FRAME_START, (grp), (cmd), (a1), (a2), (a3), WT69P3_FRAME_END }

struct wt69p3;

struct wt69p3_reg_val {
	u8 reg;
	u8 val;
};

int wt69p3_query_cmd(struct wt69p3 *mcu, const u8 *cmd,
		     size_t len, u8 *reply, size_t reply_max);
int wt69p3_write_cmd(struct wt69p3 *mcu, const u8 *cmd, size_t len);
int wt69p3_rtc_write_regs(struct wt69p3 *mcu,
			  const struct wt69p3_reg_val *fields, size_t count);
int wt69p3_rtc_read_regs(struct wt69p3 *mcu,
			 struct wt69p3_reg_val *fields, size_t count);
int wt69p3_register_notifier(struct wt69p3 *mcu, struct notifier_block *nb);
int wt69p3_unregister_notifier(struct wt69p3 *mcu, struct notifier_block *nb);

#endif /* _LINUX_MFD_WT69P3_H */
