/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef PCS_RTL_OTTO_H
#define PCS_RTL_OTTO_H

#include <linux/bitmap.h>
#include <linux/mutex.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#include "pcs-rtl-otto-regs.h"

#define RTPCS_SDS_CNT				14
#define RTPCS_MAX_LINKS_PER_SDS			8
#define RTPCS_RXCAL_POLL_MS			500
#define RTPCS_RXCAL_MAX_TRIES			3
#define RTPCS_RXCAL_RETRY_MS			1000
#define RTPCS_RXCAL_XSG_MAX_ERR_DELTA		100
#define RTPCS_RXCAL_XSG_ERR_SATURATION		0xffff00
#define RTPCS_RXMON_POLL_MS			500
#define RTPCS_RXMON_DOWN_SAMPLES		3
#define RTPCS_RXMON_RECOVERY_MS			30000

enum rtpcs_sds_type {
	RTPCS_SDS_TYPE_UNKNOWN,
	RTPCS_SDS_TYPE_5G,
	RTPCS_SDS_TYPE_10G,
};

enum rtpcs_sds_mode {
	RTPCS_SDS_MODE_OFF = 0,

	/* fiber modes */
	RTPCS_SDS_MODE_100BASEX,
	RTPCS_SDS_MODE_1000BASEX,
	RTPCS_SDS_MODE_2500BASEX,
	RTPCS_SDS_MODE_10GBASER,

	/* mii modes */
	RTPCS_SDS_MODE_SGMII,
	RTPCS_SDS_MODE_QSGMII,
	RTPCS_SDS_MODE_XSGMII,
	RTPCS_SDS_MODE_USXGMII,

	RTPCS_SDS_MODE_MAX,
};

enum rtpcs_sds_usxgmii_submode {
	RTPCS_SDS_USXGMII_SM_NONE = 0,
	RTPCS_SDS_USXGMII_SM_10GSXGMII,
	RTPCS_SDS_USXGMII_SM_10GDXGMII,
	RTPCS_SDS_USXGMII_SM_10GQXGMII,
	RTPCS_SDS_USXGMII_SM_5GSXGMII,
	RTPCS_SDS_USXGMII_SM_5GDXGMII,
	RTPCS_SDS_USXGMII_SM_2_5GSXGMII,

	RTPCS_SDS_USXGMII_SM_MAX,
};

enum rtpcs_sds_attachment {
	RTPCS_SDS_ATTACH_NONE,
	RTPCS_SDS_ATTACH_FIBER,
	RTPCS_SDS_ATTACH_DAC_SHORT,	/*  < 3m */
	RTPCS_SDS_ATTACH_DAC_LONG,	/* >= 3m */
	RTPCS_SDS_ATTACH_PHY,
};

enum rtpcs_sds_pll_type {
	RTPCS_SDS_PLL_TYPE_RING = 0,
	RTPCS_SDS_PLL_TYPE_LC = 1,
	RTPCS_SDS_PLL_TYPE_END,
};

enum rtpcs_sds_pll_speed {
	RTPCS_SDS_PLL_SPD_1000 = 0,
	RTPCS_SDS_PLL_SPD_2500 = 1,
	RTPCS_SDS_PLL_SPD_10000 = 2,
	RTPCS_SDS_PLL_SPD_END,
};

enum rtpcs_chip_version {
	RTPCS_CHIP_V1 = 0,
	RTPCS_CHIP_V2,
};

enum rtpcs_rx_phase {
	RTPCS_RX_PHASE_IDLE = 0,
	RTPCS_RX_PHASE_CALIBRATION,
	RTPCS_RX_PHASE_MONITORING,
};

struct rtpcs_ctrl;
struct rtpcs_serdes;

struct rtpcs_sds_ops {
	int (*read)(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
		    int bithigh, int bitlow);
	int (*write)(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
		     int bithigh, int bitlow, u16 value);
	/* write an arbitrary, possibly non-contiguous bitmask in a single call */
	int (*write_mask)(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			  u16 mask, u16 value);

	/* optional */
	int (*xsg_write_mask)(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			      u16 mask, u16 value);
	int (*get_xsgmii_link)(struct rtpcs_serdes *sds);
	int (*rx_calibrate)(struct rtpcs_serdes *sds);
	/* RX link watched by the link monitor, and its recovery, which rearms the monitor */
	int (*rx_link_status)(struct rtpcs_serdes *sds);
	int (*rx_recover)(struct rtpcs_serdes *sds);

	int (*set_autoneg)(struct rtpcs_serdes *sds, unsigned int neg_mode,
			   const unsigned long *advertising);
	void (*restart_autoneg)(struct rtpcs_serdes *sds);

	/* CMU management */
	int (*get_pll_select)(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type *pll);
	int (*set_pll_select)(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
			      enum rtpcs_sds_pll_type pll);
	int (*reset_cmu)(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type pll);
	/* Quiesce the SerDes without changing mode or PLL allocation. */
	int (*set_power_down)(struct rtpcs_serdes *sds, bool down);

	int (*config_polarity)(struct rtpcs_serdes *sds, unsigned int tx_pol,
			       unsigned int rx_pol);

	/* required: power down before reconfiguration */
	int (*deactivate)(struct rtpcs_serdes *sds);
	/* required: power back up */
	int (*activate)(struct rtpcs_serdes *sds);
	/* required: configure SerDes for hardware mode */
	int (*config_hw_mode)(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode);
	/* required: set hardware mode */
	int (*set_hw_mode)(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
			   enum rtpcs_sds_usxgmii_submode submode);
	/* optional: configure attachment-specific parameters */
	int (*config_attachment)(struct rtpcs_serdes *sds, enum rtpcs_sds_attachment attachment,
				 enum rtpcs_sds_mode hw_mode);
	/* optional: finalization that must follow power-up, e.g. RX calibration */
	int (*post_config)(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode);
	/* optional: power off an idle SerDes until the next configuration */
	int (*power_off)(struct rtpcs_serdes *sds);
};

struct rtpcs_serdes {
	struct rtpcs_ctrl *ctrl;
	struct fwnode_handle *fwnode;
	const struct rtpcs_sds_ops *ops;
	enum rtpcs_sds_type type;
	DECLARE_BITMAP(supported_modes, RTPCS_SDS_MODE_MAX);
	struct {
		struct regmap_field *mode;
		struct regmap_field *mode_force;	/* nullable, 931x only */
		struct regmap_field *usxgmii_submode;	/* nullable, 93xx only */
	} swcore_regs;
	struct rtpcs_link *link[RTPCS_MAX_LINKS_PER_SDS];
	s16 link_port[RTPCS_MAX_LINKS_PER_SDS];

	enum rtpcs_sds_mode hw_mode;
	enum rtpcs_sds_usxgmii_submode usxgmii_submode;
	enum rtpcs_sds_attachment attachment;
	u8 id;
	u8 num_of_links;
	bool first_start;
	struct delayed_work cali_work;
	enum rtpcs_rx_phase rx_phase;
	u8 rxcal_tries;
	struct delayed_work linkmon_work;
	u8 rxmon_down;
	u64 rxmon_recovery_after;
};

struct rtpcs_ctrl {
	struct device *dev;
	struct regmap *map;
	struct mii_bus *bus;
	const struct rtpcs_config *cfg;
	struct rtpcs_serdes serdes[RTPCS_SDS_CNT];
	struct mutex lock;

	/* meaning and source may be family-specific */
	enum rtpcs_chip_version chip_version;
};

struct rtpcs_link {
	struct rtpcs_ctrl *ctrl;
	struct phylink_pcs pcs;
	struct rtpcs_serdes *sds;
	u64 media_generation;
	int port;
	bool enabled;
};

struct rtpcs_config {
	int cpu_port;
	int mac_link_dup_sts;
	int mac_link_spd_bits;
	int mac_link_spd_sts;
	int mac_link_sts;
	int mac_rx_pause_sts;
	int mac_tx_pause_sts;
	u8 serdes_count;

	const struct phylink_pcs_ops *pcs_ops;
	const struct rtpcs_sds_ops *sds_ops;
	enum rtpcs_page phy_page;	/* page mirroring standard PHY registers (BMCR, ...) */
	enum rtpcs_page sym_err_page;	/* digital symbol-error counters */
	const s16 *sds_hw_mode_vals;   /* enum rtpcs_sds_mode, -1 = unsupported */

	int (*init)(struct rtpcs_ctrl *ctrl);
	int (*sds_probe)(struct rtpcs_serdes *sds);
};

struct rtpcs_sds_config {
	enum rtpcs_page page;
	u8 reg;
	u16 data;
};

struct rtpcs_sds_tx_config {
	u8 pre_amp;
	u8 main_amp;
	u8 post_amp;
	u8 impedance;
};

/* Common helpers */

int __rtpcs_sds_read_raw(struct rtpcs_ctrl *ctrl, int sds_id, enum rtpcs_page page,
			 int regnum, int bithigh, int bitlow);
int __rtpcs_sds_write_mask(struct rtpcs_ctrl *ctrl, int sds_id, enum rtpcs_page page,
			   int regnum, u16 mask, u16 set);
int __rtpcs_sds_write_raw(struct rtpcs_ctrl *ctrl, int sds_id, enum rtpcs_page page,
			  int regnum, int bithigh, int bitlow, u16 value);
int rtpcs_generic_sds_op_read(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			      int bithigh, int bitlow);
int rtpcs_generic_sds_op_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			       int bithigh, int bitlow, u16 value);
int rtpcs_generic_sds_op_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page,
				    int regnum, u16 mask, u16 value);
int rtpcs_sds_write_bits(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			 int bithigh, int bitlow, u16 value);
int rtpcs_sds_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			 u16 mask, u16 value);
int rtpcs_sds_read(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum);
int rtpcs_sds_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum, u16 value);
int rtpcs_sds_xsg_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			     u16 mask, u16 value);
int rtpcs_sds_xsg_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			u16 value);
struct rtpcs_serdes *rtpcs_sds_get_even(struct rtpcs_serdes *sds);
int rtpcs_generic_sds_set_autoneg(struct rtpcs_serdes *sds, unsigned int neg_mode,
				  const unsigned long *advertising);
void rtpcs_generic_sds_restart_autoneg(struct rtpcs_serdes *sds);
int rtpcs_sds_alloc_field(struct rtpcs_serdes *sds, struct regmap_field **dst,
			  u32 reg, u8 lsb, u8 msb);
int rtpcs_sds_set_swcore_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode);
void rtpcs_sds_set_cached_mode(struct rtpcs_serdes *sds,
			       enum rtpcs_sds_mode hw_mode,
			       enum rtpcs_sds_usxgmii_submode submode);
int rtpcs_sds_set_hw_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
			  enum rtpcs_sds_usxgmii_submode submode);
void rtpcs_sds_arm_linkmon(struct rtpcs_serdes *sds);
void rtpcs_sds_linkmon_work_handler(struct work_struct *work);
void rtpcs_sds_cancel_rx_work(void *data);
extern const struct phylink_pcs_ops rtpcs_pcs_ops;

/* Shared RTL93xx helpers */

int rtpcs_sds_select_pll_speed(enum rtpcs_sds_mode hw_mode, enum rtpcs_sds_pll_speed *speed);
u32 rtpcs_gray_to_binary(u32 gray_code);
unsigned int rtpcs_sign_mag_encode(int val, unsigned int sign_bit);
int rtpcs_sign_mag_decode(unsigned int val, unsigned int sign_bit);
int rtpcs_93xx_sds_set_analog_power_down(struct rtpcs_serdes *sds, bool down);
int rtpcs_93xx_sds_sym_err_get(struct rtpcs_serdes *sds,
			       enum rtpcs_sds_mode hw_mode);
void rtpcs_93xx_sds_sym_err_clear(struct rtpcs_serdes *sds,
				  enum rtpcs_sds_mode hw_mode);
int rtpcs_93xx_sds_10gr_link_status(struct rtpcs_serdes *sds, bool *latch_sts);
int rtpcs_93xx_sds_rx_link_status(struct rtpcs_serdes *sds);
int rtpcs_93xx_sds_rx_recover(struct rtpcs_serdes *sds);
int rtpcs_93xx_sds_set_autoneg(struct rtpcs_serdes *sds, unsigned int neg_mode,
			       const unsigned long *advertising);
void rtpcs_93xx_sds_usxgmii_config(struct rtpcs_serdes *sds);
int rtpcs_93xx_init(struct rtpcs_ctrl *ctrl);
int rtpcs_93xx_sds_set_mode_override(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode);
int rtpcs_93xx_sds_config_cmu(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode);
int rtpcs_93xx_sds_power_off(struct rtpcs_serdes *sds);
int rtpcs_93xx_sds_apply_usxgmii_submode(struct rtpcs_serdes *sds,
					 enum rtpcs_sds_usxgmii_submode submode);
int rtpcs_93xx_sds_set_swcore_mode(struct rtpcs_serdes *sds,
				   enum rtpcs_sds_mode hw_mode,
				   enum rtpcs_sds_usxgmii_submode submode);
void rtpcs_93xx_sds_fill_caps(struct rtpcs_serdes *sds);
int rtpcs_93xx_sds_get_cmu_page(enum rtpcs_sds_mode hw_mode);
void rtpcs_93xx_sds_arm_rxcal(struct rtpcs_serdes *sds, unsigned int delay_ms);
void rtpcs_93xx_rx_cali_work_handler(struct work_struct *work);
extern const s16 rtpcs_93xx_sds_hw_mode_vals[RTPCS_SDS_MODE_MAX];

/* Variant configurations */

extern const struct rtpcs_config rtpcs_838x_cfg;
extern const struct rtpcs_config rtpcs_839x_cfg;
extern const struct rtpcs_config rtpcs_930x_cfg;
extern const struct rtpcs_config rtpcs_931x_cfg;

#endif /* PCS_RTL_OTTO_H */
