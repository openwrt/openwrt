// SPDX-License-Identifier: GPL-2.0-only
/*
 * Freescale QorIQ P1023 Frame Manager (FMan v2) Independent Mode Ethernet Driver
 *
 * Performs full cold-reset FMan v2 initialization:
 *  - Dynamically loads FMan RISC microcode (QEF binary) via request_firmware()
 *    and uploads it to IRAM, starting both FPM RISC cores
 *  - Initializes MURAM, FMan DMA, FPM, BMI Common, and QMI Common
 *  - Configures BMI 1G RX0 (hw port 0x08) & TX0 (hw port 0x28) in Independent Mode
 *  - Configures dTSEC0 RGMII MAC and phylib PHY management via Device Tree
 */

#include <linux/atomic.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/firmware.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/skbuff.h>
#include <linux/u64_stats_sync.h>
#include <soc/fsl/qe/qe.h>

#define DRV_NAME		"p1023_fman_im"
#define P1023_FMAN_UCODE_FW	"fsl_fman_ucode_p1023.bin"

/* Offsets within FMan register space (typically 1 MiB at CCSR + 0x100000) */
#define FM_MURAM_OFF		0x000000UL
#define FM_MURAM_SIZE		0x010000UL	/* 64 KiB MURAM */
#define FM_BMI_COMMON_OFF	0x080000UL
#define FM_QMI_COMMON_OFF	0x080400UL
#define FM_BMI_RX0_OFF		0x088000UL	/* 1G RX Port 0 (hw port 0x08) */
#define FM_BMI_TX0_OFF		0x0a8000UL	/* 1G TX Port 0 (hw port 0x28) */
#define FM_DMA_OFF		0x0c2000UL
#define FM_FPM_OFF		0x0c3000UL
#define FM_IRAM_OFF		0x0c4000UL
#define FM_DTSEC0_OFF		0x0e0000UL	/* dTSEC0 MAC */
#define FM_MDIO0_OFF		0x0e1120UL	/* FMan MDIO0 */

/* Non-overlapping 64 KiB MURAM partition map */
#define FM_RX_PRAM_OFF		0x000200U	/* 256 B (0x0200..0x02ff) */
#define FM_TX_PRAM_OFF		0x000300U	/* 256 B (0x0300..0x03ff) */
#define FM_DMA_CAM_OFF		0x001000U	/* 2 KiB (0x1000..0x17ff, 4K-aligned) */
#define FM_BMI_FIFO_OFF		0x002000U	/* 48 KiB (0x2000..0xdfff, 256-aligned) */
#define FM_BMI_FIFO_SIZE	0x00c000U

/* IRAM registers */
#define IRAM_IADD		0x00
#define IRAM_IDATA		0x04
#define IRAM_READY_REG		0x0c
#define IRAM_IADD_AIE		0x80000000U
#define IRAM_READY_BIT		0x80000000U
#define FM_IRAM_SIZE_WORDS	(0x8000U / 4U)	/* 32 KiB = 8192 words */

/* BMI Port registers */
#define FMBM_RCFG		0x00
#define FMBM_RST		0x04
#define FMBM_RFED		0x10
#define FMBM_RFNE		0x20
#define FMBM_RFQD		0x60
#define FMBM_RCFG_EN		0x80000000U
#define FMBM_RCFG_IM		0x01000000U
#define FMBM_RST_BSY		0x80000000U

#define FMBM_TCFG		0x00
#define FMBM_TST		0x04
#define FMBM_TFNE		0x18
#define FMBM_TCFQD		0x20
#define FMBM_TCFNE		0x28
#define FMBM_TCFG_EN		0x80000000U
#define FMBM_TCFG_IM		0x01000000U
#define FMBM_TST_BSY		0x80000000U

/* Independent Mode Global PRAM (256 bytes in MURAM, 256-byte aligned) */
#define IM_PRAM_SIZE		0x100
#define IM_PRAM_MODE		0x00
#define IM_PRAM_RXQD_PTR	0x04
#define IM_PRAM_TXQD_PTR	0x08
#define IM_PRAM_MRBLR		0x0c	/* u16: log2(rx_buf_size) */
#define IM_PRAM_RXQD		0x20	/* 16-byte RX Queue Descriptor */
#define IM_PRAM_TXQD		0x40	/* 16-byte TX Queue Descriptor */

/* Queue Descriptor offsets relative to RXQD (0x20) or TXQD (0x40) */
#define QD_GEN			0x00	/* u16 */
#define QD_BD_BASE_HI		0x02	/* u16 (byte +1 is bits 39:32) */
#define QD_BD_BASE_LO		0x04	/* u32 */
#define QD_BD_RING_SIZE		0x08	/* u16: ring bytes (N * 16) */
#define QD_OFFSET_IN		0x0a	/* u16 */
#define QD_OFFSET_OUT		0x0c	/* u16 */

#define IM_MODE_GBL		0x20000000U
#define IM_MODE_GRACEFUL_STOP	0x00800000U

/* dTSEC0 registers */
#define DTSEC_IEVENT		0x008
#define DTSEC_IMASK		0x00c
#define DTSEC_ECNTRL		0x014
#define DTSEC_TBIPA		0x01c
#define DTSEC_TCTRL		0x040
#define DTSEC_RCTRL		0x050
#define DTSEC_MACCFG1		0x100
#define DTSEC_MACCFG2		0x104
#define DTSEC_IPGIFG		0x108
#define DTSEC_HAFDUP		0x10c
#define DTSEC_MAXFRM		0x110
#define DTSEC_MACSTNADDR1	0x140
#define DTSEC_MACSTNADDR2	0x144
#define DTSEC_IADDR0		0x180
#define DTSEC_GADDR0		0x1a0
#define DTSEC_CAR1		0x2ec
#define DTSEC_CAR2		0x2f0

#define DTSEC_ECNTRL_STEN	0x00001000U
#define DTSEC_ECNTRL_RGMII	0x00000010U	/* RGMII mode: bit 27 (0x10) */
#define DTSEC_ECNTRL_RPM	0x00000020U	/* Reduced pin mode for MII 10/100 */
#define DTSEC_ECNTRL_R100M	0x00000002U	/* R100M: 100 Mbps when RPM=1 */

#define DTSEC_RCTRL_PROM	0x00000009U	/* UPROM=0x08 | MPROM=0x01 */
#define DTSEC_MACCFG1_TX_EN	0x00000001U
#define DTSEC_MACCFG1_RX_EN	0x00000004U
#define DTSEC_MACCFG1_SOFT_RST	0x80000000U

/* Ring & buffer sizing */
#define RX_RING_SIZE		512
#define TX_RING_SIZE		256
#define PKT_BUF_SHIFT		11
#define PKT_BUF_SIZE		(1U << PKT_BUF_SHIFT)	/* 2048 bytes */

/* 16-byte FMan Independent Mode Buffer Descriptor (big-endian in RAM) */
struct fm_im_bd {
	__be16 status;
	__be16 len;
	__be32 res0;
	__be16 res1;
	__be16 buf_hi;
	__be32 buf_lo;
} __packed;

#define RXBD_EMPTY		0x8000U
#define RXBD_LAST		0x0800U
#define RXBD_ERR_MASK		0x003fU

#define TXBD_READY		0x8000U
#define TXBD_LAST		0x0800U

struct p1023_priv {
	struct net_device *ndev;
	struct device *dev;
	struct napi_struct napi;
	struct hrtimer poll_timer;
	spinlock_t tx_lock;	/* protects TX ring and tx_dirty/tx_idx */

	void __iomem *fman;
	void __iomem *muram;
	void __iomem *bmi_rx0;
	void __iomem *bmi_tx0;
	void __iomem *dtsec0;
	void __iomem *rx_pram;
	void __iomem *tx_pram;

	u32 rx_pram_off;
	u32 tx_pram_off;

	const __be32 *ucode;
	u32 ucode_words;

	struct fm_im_bd *rx_bd;
	dma_addr_t rx_bd_dma;
	struct fm_im_bd *tx_bd;
	dma_addr_t tx_bd_dma;

	struct sk_buff *rx_skbs[RX_RING_SIZE];
	dma_addr_t rx_dma[RX_RING_SIZE];
	struct sk_buff *tx_skbs[TX_RING_SIZE];
	dma_addr_t tx_dma[TX_RING_SIZE];
	u16 tx_dma_len[TX_RING_SIZE];

	u16 rx_idx;
	u16 tx_idx;
	u16 tx_dirty;
	u32 poll_ns;
	bool running;
	bool fixed_link;
	bool hw_wedged;

	int last_link;
	int last_speed;
	int last_duplex;

	struct u64_stats_sync rx_syncp;
	u64 rx_packets;
	u64 rx_bytes;
	u64 rx_errors;
	u64 rx_dropped;

	struct u64_stats_sync tx_syncp;
	u64 tx_packets;
	u64 tx_bytes;
	atomic_long_t tx_dropped;
};

static void p1023_read_hw_mac(struct p1023_priv *priv, u8 *mac)
{
	u32 a1 = ioread32be(priv->dtsec0 + DTSEC_MACSTNADDR1);
	u32 a2 = ioread32be(priv->dtsec0 + DTSEC_MACSTNADDR2);

	mac[0] = (a2 >> 16) & 0xff;
	mac[1] = (a2 >> 24) & 0xff;
	mac[2] = (a1 >> 0) & 0xff;
	mac[3] = (a1 >> 8) & 0xff;
	mac[4] = (a1 >> 16) & 0xff;
	mac[5] = (a1 >> 24) & 0xff;
}

static void p1023_program_mac_addr(struct p1023_priv *priv, const u8 *mac)
{
	u32 a1, a2;

	/*
	 * dTSEC MACSTNADDR1 holds octets 5,4,3,2 (b5<<24 | b4<<16 | b3<<8 | b2)
	 * dTSEC MACSTNADDR2 holds octets 1,0 in upper 16 bits (b1<<24 | b0<<16)
	 */
	a1 = ((u32)mac[5] << 24) | ((u32)mac[4] << 16) |
	     ((u32)mac[3] << 8) | ((u32)mac[2]);
	a2 = ((u32)mac[1] << 24) | ((u32)mac[0] << 16);

	iowrite32be(a1, priv->dtsec0 + DTSEC_MACSTNADDR1);
	iowrite32be(a2, priv->dtsec0 + DTSEC_MACSTNADDR2);
}

static void p1023_configure_dtsec_speed(struct p1023_priv *priv,
					int speed, int duplex)
{
	u32 ecntrl, maccfg2;

	if (speed == SPEED_100) {
		ecntrl = DTSEC_ECNTRL_STEN | DTSEC_ECNTRL_RGMII |
			 DTSEC_ECNTRL_RPM | DTSEC_ECNTRL_R100M;
		maccfg2 = 0x00007106U;
	} else if (speed == SPEED_10) {
		ecntrl = DTSEC_ECNTRL_STEN | DTSEC_ECNTRL_RGMII |
			 DTSEC_ECNTRL_RPM;
		maccfg2 = 0x00007106U;
	} else {
		/* Default 1000 Mbps RGMII */
		ecntrl = DTSEC_ECNTRL_STEN | DTSEC_ECNTRL_RGMII;
		maccfg2 = 0x00007206U;
	}

	if (duplex)
		maccfg2 |= 0x00000001U;

	iowrite32be(ecntrl, priv->dtsec0 + DTSEC_ECNTRL);
	iowrite32be(maccfg2, priv->dtsec0 + DTSEC_MACCFG2);
}

static int p1023_parse_ucode_fw(struct device *dev, const struct firmware *fw,
				const __be32 **code_out, u32 *words_out)
{
	const struct qe_firmware *qef;
	const struct qe_microcode *mc;
	u32 fw_len, stored_crc, calc_crc, code_off, ucode_words;
	size_t min_len = sizeof(*qef) + sizeof(*mc) + sizeof(__be32);
	size_t hdr_min, payload_end;

	if (fw->size < min_len) {
		dev_err(dev, "FMan firmware too small (%zu bytes)\n", fw->size);
		return -EINVAL;
	}

	qef = (const struct qe_firmware *)fw->data;
	fw_len = be32_to_cpu(qef->header.length);
	if (fw_len != fw->size) {
		dev_err(dev, "FMan firmware length mismatch (hdr=%u, file=%zu)\n",
			fw_len, fw->size);
		return -EINVAL;
	}

	if (memcmp(qef->header.magic, "QEF", 3) != 0 ||
	    qef->header.version != 1) {
		dev_err(dev, "invalid FMan firmware header magic/version\n");
		return -EINVAL;
	}

	payload_end = fw_len - sizeof(__be32);
	stored_crc = be32_to_cpu(*((const __be32 *)(fw->data + payload_end)));
	calc_crc = crc32(0, fw->data, payload_end);
	if (calc_crc != stored_crc) {
		dev_err(dev, "FMan firmware CRC mismatch (calc=0x%08x, hdr=0x%08x)\n",
			calc_crc, stored_crc);
		return -EINVAL;
	}

	if (qef->count < 1) {
		dev_err(dev, "FMan firmware contains no microcode entries\n");
		return -EINVAL;
	}

	hdr_min = sizeof(*qef) + (size_t)qef->count * sizeof(*mc);
	mc = &qef->microcode[0];
	code_off = be32_to_cpu(mc->code_offset);
	ucode_words = be32_to_cpu(mc->count);

	if (!ucode_words || ucode_words > FM_IRAM_SIZE_WORDS ||
	    (code_off & 3) || hdr_min > payload_end ||
	    code_off < hdr_min || code_off > payload_end ||
	    ucode_words > (payload_end - code_off) / sizeof(__be32)) {
		dev_err(dev, "invalid FMan microcode offset/size (off=0x%x, words=%u)\n",
			code_off, ucode_words);
		return -EINVAL;
	}

	dev_info(dev, "validated FMan microcode v%u.%u.%u (%u words)\n",
		 mc->major, mc->minor, mc->revision, ucode_words);

	*code_out = (const __be32 *)(fw->data + code_off);
	*words_out = ucode_words;
	return 0;
}

static int p1023_load_ucode(struct p1023_priv *priv)
{
	const struct firmware *fw = NULL;
	const __be32 *code = NULL;
	u32 words = 0;
	int ret;

	ret = request_firmware(&fw, P1023_FMAN_UCODE_FW, priv->dev);
	if (ret) {
		dev_err(priv->dev, "failed to load %s: %d\n",
			P1023_FMAN_UCODE_FW, ret);
		return ret;
	}

	ret = p1023_parse_ucode_fw(priv->dev, fw, &code, &words);
	if (ret) {
		release_firmware(fw);
		return ret;
	}

	priv->ucode = devm_kmemdup(priv->dev, code, words * sizeof(__be32),
				   GFP_KERNEL);
	release_firmware(fw);
	if (!priv->ucode)
		return -ENOMEM;

	priv->ucode_words = words;
	return 0;
}

static int p1023_upload_ucode(struct p1023_priv *priv, const __be32 *code,
			      u32 ucode_words)
{
	void __iomem *iram = priv->fman + FM_IRAM_OFF;
	u32 pad_words, last_off, last_word;
	int i;

	if (ioread32be(iram + IRAM_READY_REG) & IRAM_READY_BIT) {
		dev_info(priv->dev, "FMan IRAM microcode already active (0x%08x)\n",
			 ioread32be(iram + IRAM_READY_REG));
		return 0;
	}

	/* 1. Enable auto-increment from 0 and fill all 32 KiB IRAM with 0xffffffff */
	iowrite32be(IRAM_IADD_AIE, iram + IRAM_IADD);
	for (i = 0; i < 1000; i++) {
		if (ioread32be(iram + IRAM_IADD) == IRAM_IADD_AIE)
			break;
		udelay(1);
	}
	for (i = 0; i < FM_IRAM_SIZE_WORDS; i++)
		iowrite32be(0xffffffffU, iram + IRAM_IDATA);

	iowrite32be((FM_IRAM_SIZE_WORDS - 1) * 4, iram + IRAM_IADD);
	/* Ensure IADD write completes before polling IRAM_IDATA */
	mb();
	for (i = 0; i < 1000; i++) {
		if (ioread32be(iram + IRAM_IDATA) == 0xffffffffU)
			break;
		udelay(1);
	}

	/* 2. Enable auto-increment from 0 and write FMan v2 microcode */
	iowrite32be(IRAM_IADD_AIE, iram + IRAM_IADD);
	for (i = 0; i < 1000; i++) {
		if (ioread32be(iram + IRAM_IADD) == IRAM_IADD_AIE)
			break;
		udelay(1);
	}

	for (i = 0; i < ucode_words; i++)
		iowrite32be(be32_to_cpu(code[i]), iram + IRAM_IDATA);

	pad_words = (4U - (ucode_words & 3U)) & 3U;
	for (i = 0; i < pad_words; i++)
		iowrite32be(0xffffffffU, iram + IRAM_IDATA);

	/* 3. Verify last microcode word landed in IRAM */
	last_off = (ucode_words - 1) * 4;
	last_word = be32_to_cpu(code[ucode_words - 1]);
	iowrite32be(last_off, iram + IRAM_IADD);
	/* Ensure IADD write completes before reading back last IRAM word */
	mb();
	for (i = 0; i < 1000; i++) {
		if (ioread32be(iram + IRAM_IDATA) == last_word)
			break;
		udelay(1);
	}
	if (i == 1000) {
		dev_err(priv->dev, "IRAM microcode verification timeout at 0x%x\n",
			last_off);
		return -ETIMEDOUT;
	}

	/* 4. Point IADD to 0x0 and assert IRAM_READY */
	iowrite32be(0x00000000U, iram + IRAM_IADD);
	iowrite32be(IRAM_READY_BIT, iram + IRAM_READY_REG);
	/* Ensure IRAM_READY is visible to FMan RISC cores before delay */
	mb();
	udelay(500);
	return 0;
}

static int p1023_fman_hw_init(struct p1023_priv *priv, const u8 *mac,
			      bool force_reset)
{
	void __iomem *fpm = priv->fman + FM_FPM_OFF;
	void __iomem *dma = priv->fman + FM_DMA_OFF;
	void __iomem *bmi_com = priv->fman + FM_BMI_COMMON_OFF;
	void __iomem *qmi_com = priv->fman + FM_QMI_COMMON_OFF;
	void __iomem *mdio0 = priv->fman + FM_MDIO0_OFF;
	u32 val, miimcfg;
	bool is_active;
	int i, ret;

	/* Stop dTSEC0 RX/TX if active */
	val = ioread32be(priv->dtsec0 + DTSEC_MACCFG1);
	iowrite32be(val & ~(DTSEC_MACCFG1_RX_EN | DTSEC_MACCFG1_TX_EN),
		    priv->dtsec0 + DTSEC_MACCFG1);

	/* Preserve FMan MDIO0 clock divider */
	miimcfg = ioread32be(mdio0 + 0x00);
	if (!miimcfg || (miimcfg & 0x80000000U))
		miimcfg = 0x00000007U;

	is_active = (ioread32be(priv->fman + FM_IRAM_OFF + IRAM_READY_REG) &
		     IRAM_READY_BIT) != 0;
	if (is_active && !force_reset) {
		u32 off;
		bool rx_busy = true;
		bool tx_busy = true;

		/* Quiesce any active bootloader BMI ports before modifying shared FMan regs */
		val = ioread32be(priv->bmi_rx0 + FMBM_RCFG);
		iowrite32be(val & ~FMBM_RCFG_EN, priv->bmi_rx0 + FMBM_RCFG);
		off = ioread32be(priv->bmi_rx0 + FMBM_RFQD);
		if (off && off <= (FM_MURAM_SIZE - IM_PRAM_SIZE)) {
			val = ioread32be(priv->muram + off + IM_PRAM_MODE);
			iowrite32be(val | IM_MODE_GRACEFUL_STOP,
				    priv->muram + off + IM_PRAM_MODE);
		}
		for (i = 0; i < 5000; i++) {
			if (!(ioread32be(priv->bmi_rx0 + FMBM_RST) & FMBM_RST_BSY)) {
				rx_busy = false;
				break;
			}
			udelay(1);
		}

		val = ioread32be(priv->bmi_tx0 + FMBM_TCFG);
		iowrite32be(val & ~FMBM_TCFG_EN, priv->bmi_tx0 + FMBM_TCFG);
		off = ioread32be(priv->bmi_tx0 + FMBM_TCFQD);
		if (off && off <= (FM_MURAM_SIZE - IM_PRAM_SIZE)) {
			val = ioread32be(priv->muram + off + IM_PRAM_MODE);
			iowrite32be(val | IM_MODE_GRACEFUL_STOP,
				    priv->muram + off + IM_PRAM_MODE);
		}
		for (i = 0; i < 5000; i++) {
			if (!(ioread32be(priv->bmi_tx0 + FMBM_TST) & FMBM_TST_BSY)) {
				tx_busy = false;
				break;
			}
			udelay(1);
		}

		if (rx_busy || tx_busy) {
			dev_warn(priv->dev,
				 "bootloader BMI port still busy (rx=%d, tx=%d), forcing FMan reset\n",
				 rx_busy, tx_busy);
			force_reset = true;
		}
	}

	if (force_reset || !is_active) {
		/* Halt RISC cores and DMA engines before soft reset */
		iowrite32be(0x00000000U, fpm + 0x70);
		iowrite32be(0x00000000U, dma + 0x04);
		/* Ensure RISC and DMA halt writes complete before issuing soft reset */
		mb();

		/* 1. FMan Soft Reset (fm_rstc = 0x80000000) */
		iowrite32be(0x80000000U, fpm + 0xcc);
		/* Ensure reset command is posted before polling fm_rstc */
		mb();
		for (i = 0; i < 20000; i++) {
			if (!(ioread32be(fpm + 0xcc) & 0x80000000U))
				break;
			udelay(1);
		}
		if (i == 20000) {
			dev_err(priv->dev,
				"FMan soft reset timeout (fm_rstc=0x%08x)\n",
				ioread32be(fpm + 0xcc));
			return -ETIMEDOUT;
		}
		udelay(200);

		/* Restore MDIO0 clock config & move internal TBI PHY away from addr 0 */
		iowrite32be(miimcfg, mdio0 + 0x00);
		iowrite32be(0x0000001fU, priv->dtsec0 + DTSEC_TBIPA);

		/* 2. Zero all 64 KiB MURAM before microcode upload */
		for (i = 0; i < FM_MURAM_SIZE; i += 4)
			iowrite32be(0, priv->muram + i);
		/* Ensure MURAM zeroing completes before microcode upload */
		wmb();

		/* 3. Upload cached FMan RISC microcode to IRAM */
		ret = p1023_upload_ucode(priv, priv->ucode, priv->ucode_words);
		if (ret)
			return ret;
	} else {
		dev_info(priv->dev,
			 "preserving bootloader FMan & microcode state\n");
	}

	/* 4. FMan DMA Init */
	val = ioread32be(dma + 0x00);
	iowrite32be(val | 0x0f000000U, dma + 0x00);	/* fmdmsr: clear sticky */
	iowrite32be(0x20286830U, dma + 0x04);		/* fmdmmr: CEN, AID_OVERRIDE, 32 CAM */
	iowrite32be(0x0c060006U, dma + 0x08);		/* fmdmtr */
	iowrite32be(0x08040004U, dma + 0x0c);		/* fmdmhy */
	iowrite32be(0x00000000U, dma + 0x10);		/* fmdmsetr */
	iowrite32be(0x00000000U, dma + 0x28);		/* fmdmwcr */
	iowrite32be(FM_DMA_CAM_OFF, dma + 0x2c);	/* fmdm_muram_cam = 0x1000 */
	/* DMA port rate limiters: port 8 -> 0x70, port 40 -> 0xb0 */
	iowrite32be(0x00000000U, dma + 0x60 + (8 / 2) * 4);
	iowrite32be(0x00000000U, dma + 0x60 + (40 / 2) * 4);

	/* 5. FPM Init & Per-Port RISC Binding */
	iowrite32be(0x00000000U, fpm + 0x0c);		/* fmfp_tnc = 0 in IM */
	iowrite32be(0x00000000U, fpm + 0x10);		/* fmfp_prc1 = 0 in IM */
	iowrite32be(0x00000000U, fpm + 0x14);		/* fmfp_prc2 = 0 in IM */

	/* Bind Port 8 (RX0) to RISC #0 and Port 40 (TX0) to RISC #1 */
	iowrite32be((8U << 24) | 0x00010001U, fpm + 0x04);
	iowrite32be((40U << 24) | 0x00020002U, fpm + 0x04);

	iowrite32be(0xe0000000U, fpm + 0xdc);		/* fmfp_ee: clear sticky, mask IRQ */
	iowrite32be(0xffffffffU, fpm + 0xe0);		/* fmfp_cev0 */
	iowrite32be(0xffffffffU, fpm + 0xe4);		/* fmfp_cev1 */
	iowrite32be(0xffffffffU, fpm + 0xe8);		/* fmfp_cev2 */
	iowrite32be(0xffffffffU, fpm + 0xec);		/* fmfp_cev3 */
	iowrite32be(0x00000000U, fpm + 0x1c);		/* fmfp_brkc */

	/* Enable RISC cores with Soft Force Execution (SFE = 0x08000000 | 0x0000c000) */
	iowrite32be(0x0800c000U, fpm + 0x70);		/* fmfp_rcr: enable RISC 0 & 1 with SFE */
	mb();
	udelay(1000);

	/* 6. BMI_COMMON & QMI_COMMON Init */
	val = (((FM_BMI_FIFO_SIZE >> 8) - 1U) << 16) | (FM_BMI_FIFO_OFF >> 8);
	iowrite32be(val, bmi_com + 0x04);		/* fmbm_cfg1 = 0x00bf0020 */
	iowrite32be(0x002f000bU, bmi_com + 0x08);	/* fmbm_cfg2: 48 tasks, 12 open DMAs */
	iowrite32be(0xf0000000U, bmi_com + 0x20);	/* fmbm_ievr: clear events */
	iowrite32be(0x00000000U, bmi_com + 0x24);	/* fmbm_ier: mask IRQs */

	/* Per-port tasks/DMAs & FIFO sizes for Port 8 (RX0) and Port 40 (TX0) */
	iowrite32be(0x02020101U, bmi_com + 0x100 + 8 * 4);
	iowrite32be(0x0010003fU, bmi_com + 0x200 + 8 * 4);
	iowrite32be(0x00000000U, bmi_com + 0x300 + 8 * 4);

	iowrite32be(0x02020101U, bmi_com + 0x100 + 40 * 4);
	iowrite32be(0x00000013U, bmi_com + 0x200 + 40 * 4);
	iowrite32be(0x00000000U, bmi_com + 0x300 + 40 * 4);

	iowrite32be(0xc0000000U, qmi_com + 0x08);
	iowrite32be(0x00000000U, qmi_com + 0x0c);
	iowrite32be(0x80000000U, qmi_com + 0x14);
	iowrite32be(0x00000000U, qmi_com + 0x18);

	/* Start BMI free buffer pool & QMI */
	iowrite32be(0x80000000U, bmi_com + 0x00);	/* fmbm_init */
	iowrite32be(0xc0000000U, qmi_com + 0x00);	/* fmqm_gc */
	mb();
	udelay(200);

	/* 7. BMI_RX0 Independent Mode Port Config (disabled until ndo_open) */
	iowrite32be(FMBM_RCFG_IM, priv->bmi_rx0 + 0x00);	/* fmbm_rcfg: IM=1 */
	iowrite32be(0x00100000U, priv->bmi_rx0 + 0x08);		/* fmbm_rda */
	iowrite32be(0x00ff00bfU, priv->bmi_rx0 + 0x0c);		/* fmbm_rfp */
	iowrite32be(0x00040000U, priv->bmi_rx0 + FMBM_RFED);	/* fmbm_rfed: strip 4B FCS */
	iowrite32be(0x00000001U, priv->bmi_rx0 + 0x14);		/* fmbm_ricp: 1 */
	iowrite32be(0x0000000aU, priv->bmi_rx0 + FMBM_RFNE);	/* NIA = 0x0a (IM RX) */
	iowrite32be(0x003c0000U, priv->bmi_rx0 + 0x24);		/* fmbm_rfca */
	iowrite32be(0x00d40000U, priv->bmi_rx0 + 0x70);		/* fmbm_rebm */
	iowrite32be(0xffffffffU, priv->bmi_rx0 + 0x68);		/* fmbm_rievr */
	iowrite32be(0x00000000U, priv->bmi_rx0 + 0x6c);		/* fmbm_rier */
	iowrite32be(0x80000000U, priv->bmi_rx0 + 0x200);	/* fmbm_rstc */
	iowrite32be(0x80000000U, priv->bmi_rx0 + 0x280);	/* fmbm_rpc */
	iowrite32be(priv->rx_pram_off, priv->bmi_rx0 + FMBM_RFQD);

	/* 8. BMI_TX0 Independent Mode Port Config (disabled until ndo_open) */
	iowrite32be(FMBM_TCFG_IM, priv->bmi_tx0 + 0x00);	/* fmbm_tcfg: IM=1 */
	iowrite32be(0x00000000U, priv->bmi_tx0 + 0x08);		/* fmbm_tda */
	iowrite32be(0x00001013U, priv->bmi_tx0 + 0x0c);		/* fmbm_tfp */
	iowrite32be(0x00000000U, priv->bmi_tx0 + 0x10);		/* fmbm_tfed */
	iowrite32be(0x00000008U, priv->bmi_tx0 + FMBM_TFNE);	/* NIA = 0x08 (IM TX) */
	iowrite32be(0x00040000U, priv->bmi_tx0 + 0x1c);		/* fmbm_tfca */
	iowrite32be(0x00000008U, priv->bmi_tx0 + FMBM_TCFNE);	/* NIA = 0x08 (IM TX) */
	iowrite32be(0x80000000U, priv->bmi_tx0 + 0x200);	/* fmbm_tstc */
	iowrite32be(0x80000000U, priv->bmi_tx0 + 0x280);	/* fmbm_tpc */
	iowrite32be(priv->tx_pram_off, priv->bmi_tx0 + FMBM_TCFQD);

	/* 9. dTSEC0 Cold-Boot Init */
	iowrite32be(DTSEC_MACCFG1_SOFT_RST, priv->dtsec0 + DTSEC_MACCFG1);
	udelay(20);
	iowrite32be(0x00000000U, priv->dtsec0 + DTSEC_MACCFG1);
	udelay(20);

	iowrite32be(0x0000001fU, priv->dtsec0 + DTSEC_TBIPA);
	iowrite32be(0x00000000U, priv->dtsec0 + DTSEC_IMASK);
	iowrite32be(0xffffffffU, priv->dtsec0 + DTSEC_IEVENT);
	p1023_configure_dtsec_speed(priv, SPEED_1000, DUPLEX_FULL);
	iowrite32be(0x40605060U, priv->dtsec0 + DTSEC_IPGIFG);
	iowrite32be(0x0001f037U, priv->dtsec0 + DTSEC_HAFDUP);
	iowrite32be(0x00000600U, priv->dtsec0 + DTSEC_MAXFRM);
	iowrite32be(0x00000000U, priv->dtsec0 + DTSEC_TCTRL);
	iowrite32be(DTSEC_RCTRL_PROM, priv->dtsec0 + DTSEC_RCTRL);

	for (i = 0; i < 8; i++) {
		iowrite32be(0x00000000U, priv->dtsec0 + DTSEC_IADDR0 + i * 4);
		iowrite32be(0xffffffffU, priv->dtsec0 + DTSEC_GADDR0 + i * 4);
	}

	/* Clear RMON carry registers */
	iowrite32be(0xffffffffU, priv->dtsec0 + DTSEC_CAR1);
	iowrite32be(0xffffffffU, priv->dtsec0 + DTSEC_CAR2);

	p1023_program_mac_addr(priv, mac);
	/* Ensure all cold-boot MMIO writes complete before returning */
	mb();
	return 0;
}

static int p1023_graceful_stop_ports(struct p1023_priv *priv)
{
	bool rx_busy = true;
	bool tx_busy = true;
	u32 val, off;
	int i, ret;

	/* Disable dTSEC0 RX/TX first */
	val = ioread32be(priv->dtsec0 + DTSEC_MACCFG1);
	iowrite32be(val & ~(DTSEC_MACCFG1_RX_EN | DTSEC_MACCFG1_TX_EN),
		    priv->dtsec0 + DTSEC_MACCFG1);

	/* Stop BMI RX0 */
	val = ioread32be(priv->bmi_rx0 + FMBM_RCFG);
	iowrite32be(val & ~FMBM_RCFG_EN, priv->bmi_rx0 + FMBM_RCFG);
	off = ioread32be(priv->bmi_rx0 + FMBM_RFQD);
	if (off && off <= (FM_MURAM_SIZE - IM_PRAM_SIZE)) {
		val = ioread32be(priv->muram + off + IM_PRAM_MODE);
		iowrite32be(val | IM_MODE_GRACEFUL_STOP,
			    priv->muram + off + IM_PRAM_MODE);
	}
	for (i = 0; i < 5000; i++) {
		if (!(ioread32be(priv->bmi_rx0 + FMBM_RST) & FMBM_RST_BSY)) {
			rx_busy = false;
			break;
		}
		udelay(1);
	}

	/* Stop BMI TX0 */
	val = ioread32be(priv->bmi_tx0 + FMBM_TCFG);
	iowrite32be(val & ~FMBM_TCFG_EN, priv->bmi_tx0 + FMBM_TCFG);
	off = ioread32be(priv->bmi_tx0 + FMBM_TCFQD);
	if (off && off <= (FM_MURAM_SIZE - IM_PRAM_SIZE)) {
		val = ioread32be(priv->muram + off + IM_PRAM_MODE);
		iowrite32be(val | IM_MODE_GRACEFUL_STOP,
			    priv->muram + off + IM_PRAM_MODE);
	}
	for (i = 0; i < 5000; i++) {
		if (!(ioread32be(priv->bmi_tx0 + FMBM_TST) & FMBM_TST_BSY)) {
			tx_busy = false;
			break;
		}
		udelay(1);
	}

	if (!rx_busy && !tx_busy)
		return 0;

	netdev_warn(priv->ndev,
		    "BMI port stop timed out (rx_busy=%d, tx_busy=%d), resetting FMan\n",
		    rx_busy, tx_busy);

	ret = p1023_fman_hw_init(priv, priv->ndev->dev_addr, true);
	if (ret) {
		netdev_err(priv->ndev,
			   "FMan reset after port stop timeout failed (%d); leaving rings pinned\n",
			   ret);
		priv->hw_wedged = true;
		return ret;
	}

	priv->hw_wedged = false;
	return 0;
}

static void p1023_free_ring_skbs(struct p1023_priv *priv)
{
	int i;

	for (i = 0; i < RX_RING_SIZE; i++) {
		if (priv->rx_skbs[i]) {
			dma_unmap_single(priv->dev, priv->rx_dma[i],
					 PKT_BUF_SIZE, DMA_FROM_DEVICE);
			dev_kfree_skb_any(priv->rx_skbs[i]);
			priv->rx_skbs[i] = NULL;
		}
	}
	for (i = 0; i < TX_RING_SIZE; i++) {
		if (priv->tx_skbs[i]) {
			dma_unmap_single(priv->dev, priv->tx_dma[i],
					 priv->tx_dma_len[i], DMA_TO_DEVICE);
			dev_kfree_skb_any(priv->tx_skbs[i]);
			priv->tx_skbs[i] = NULL;
		}
	}
}

static int p1023_setup_rings_and_pram(struct p1023_priv *priv)
{
	int i;

	p1023_free_ring_skbs(priv);
	memset(priv->rx_bd, 0, RX_RING_SIZE * sizeof(struct fm_im_bd));
	memset(priv->tx_bd, 0, TX_RING_SIZE * sizeof(struct fm_im_bd));

	for (i = 0; i < RX_RING_SIZE; i++) {
		struct sk_buff *skb = netdev_alloc_skb(priv->ndev, PKT_BUF_SIZE);
		dma_addr_t bphys;

		if (!skb) {
			netdev_err(priv->ndev, "failed to alloc rx skb %d\n", i);
			goto err_free_rings;
		}
		bphys = dma_map_single(priv->dev, skb->data,
				       PKT_BUF_SIZE, DMA_FROM_DEVICE);
		if (dma_mapping_error(priv->dev, bphys)) {
			dev_kfree_skb_any(skb);
			netdev_err(priv->ndev, "failed to DMA-map rx skb %d\n", i);
			goto err_free_rings;
		}
		priv->rx_skbs[i] = skb;
		priv->rx_dma[i] = bphys;
		priv->rx_bd[i].buf_hi = 0;
		priv->rx_bd[i].buf_lo = cpu_to_be32((u32)bphys);
		priv->rx_bd[i].len = 0;
		priv->rx_bd[i].status = cpu_to_be16(RXBD_EMPTY);
	}
	dma_wmb();

	priv->rx_idx = 0;
	priv->tx_idx = 0;
	priv->tx_dirty = 0;

	/* Zero and populate RX PRAM in MURAM */
	for (i = 0; i < IM_PRAM_SIZE; i += 4)
		iowrite32be(0, priv->rx_pram + i);

	iowrite32be(IM_MODE_GBL | IM_MODE_GRACEFUL_STOP,
		    priv->rx_pram + IM_PRAM_MODE);
	iowrite32be(priv->rx_pram_off + IM_PRAM_RXQD,
		    priv->rx_pram + IM_PRAM_RXQD_PTR);
	iowrite16be(PKT_BUF_SHIFT, priv->rx_pram + IM_PRAM_MRBLR);
	iowrite16be(0, priv->rx_pram + IM_PRAM_RXQD + QD_GEN);
	iowrite16be(0, priv->rx_pram + IM_PRAM_RXQD + QD_BD_BASE_HI);
	iowrite32be((u32)priv->rx_bd_dma,
		    priv->rx_pram + IM_PRAM_RXQD + QD_BD_BASE_LO);
	iowrite16be(RX_RING_SIZE * sizeof(struct fm_im_bd),
		    priv->rx_pram + IM_PRAM_RXQD + QD_BD_RING_SIZE);
	iowrite16be(0, priv->rx_pram + IM_PRAM_RXQD + QD_OFFSET_IN);
	iowrite16be(0, priv->rx_pram + IM_PRAM_RXQD + QD_OFFSET_OUT);

	/* Zero and populate TX PRAM in MURAM */
	for (i = 0; i < IM_PRAM_SIZE; i += 4)
		iowrite32be(0, priv->tx_pram + i);

	iowrite32be(IM_MODE_GBL | IM_MODE_GRACEFUL_STOP,
		    priv->tx_pram + IM_PRAM_MODE);
	iowrite32be(priv->tx_pram_off + IM_PRAM_TXQD,
		    priv->tx_pram + IM_PRAM_TXQD_PTR);
	iowrite16be(0, priv->tx_pram + IM_PRAM_TXQD + QD_GEN);
	iowrite16be(0, priv->tx_pram + IM_PRAM_TXQD + QD_BD_BASE_HI);
	iowrite32be((u32)priv->tx_bd_dma,
		    priv->tx_pram + IM_PRAM_TXQD + QD_BD_BASE_LO);
	iowrite16be(TX_RING_SIZE * sizeof(struct fm_im_bd),
		    priv->tx_pram + IM_PRAM_TXQD + QD_BD_RING_SIZE);
	iowrite16be(0, priv->tx_pram + IM_PRAM_TXQD + QD_OFFSET_IN);
	iowrite16be(0, priv->tx_pram + IM_PRAM_TXQD + QD_OFFSET_OUT);

	/* Bind PRAM offsets in BMI RX0 & TX0 */
	iowrite32be(priv->rx_pram_off, priv->bmi_rx0 + FMBM_RFQD);
	iowrite32be(priv->tx_pram_off, priv->bmi_tx0 + FMBM_TCFQD);
	/* Ensure PRAM and BMI pointer writes complete before enabling ports */
	mb();
	return 0;

err_free_rings:
	p1023_free_ring_skbs(priv);
	memset(priv->rx_bd, 0, RX_RING_SIZE * sizeof(struct fm_im_bd));
	dma_wmb();
	return -ENOMEM;
}

static void p1023_adjust_link(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct phy_device *phydev = ndev->phydev;
	bool changed = false;

	if (!phydev)
		return;

	if (phydev->link) {
		if (!priv->last_link ||
		    priv->last_speed != phydev->speed ||
		    priv->last_duplex != phydev->duplex) {
			p1023_configure_dtsec_speed(priv, phydev->speed,
						    phydev->duplex);
			priv->last_link = 1;
			priv->last_speed = phydev->speed;
			priv->last_duplex = phydev->duplex;
			changed = true;
		}
	} else if (priv->last_link) {
		priv->last_link = 0;
		priv->last_speed = 0;
		priv->last_duplex = -1;
		changed = true;
	}

	if (changed)
		phy_print_status(phydev);
}

static void p1023_reclaim_tx(struct p1023_priv *priv)
{
	while (priv->tx_dirty != priv->tx_idx) {
		struct fm_im_bd *bd = &priv->tx_bd[priv->tx_dirty];
		u16 status = be16_to_cpu(READ_ONCE(bd->status));

		if (status & TXBD_READY)
			break;

		if (priv->tx_skbs[priv->tx_dirty]) {
			dma_unmap_single(priv->dev,
					 priv->tx_dma[priv->tx_dirty],
					 priv->tx_dma_len[priv->tx_dirty],
					 DMA_TO_DEVICE);
			dev_consume_skb_any(priv->tx_skbs[priv->tx_dirty]);
			priv->tx_skbs[priv->tx_dirty] = NULL;
		}
		bd->status = 0;
		bd->len = 0;
		priv->tx_dirty = (priv->tx_dirty + 1) % TX_RING_SIZE;
	}

	if (netif_queue_stopped(priv->ndev)) {
		u16 next = (priv->tx_idx + 1) % TX_RING_SIZE;

		if (next != priv->tx_dirty)
			netif_wake_queue(priv->ndev);
	}
}

static int p1023_napi_poll(struct napi_struct *napi, int budget)
{
	struct p1023_priv *priv = container_of(napi, struct p1023_priv, napi);
	struct net_device *ndev = priv->ndev;
	unsigned long flags;
	int work_done = 0;

	spin_lock_irqsave(&priv->tx_lock, flags);
	p1023_reclaim_tx(priv);
	spin_unlock_irqrestore(&priv->tx_lock, flags);

	while (work_done < budget) {
		struct fm_im_bd *bd = &priv->rx_bd[priv->rx_idx];
		u16 status = be16_to_cpu(READ_ONCE(bd->status));
		struct sk_buff *skb = priv->rx_skbs[priv->rx_idx];
		u16 pkt_len;

		if (status & RXBD_EMPTY)
			break;

		dma_rmb();
		pkt_len = be16_to_cpu(READ_ONCE(bd->len));

		if (unlikely(!skb)) {
			u64_stats_update_begin(&priv->rx_syncp);
			priv->rx_errors++;
			u64_stats_update_end(&priv->rx_syncp);
			break;
		}

		if ((status & RXBD_ERR_MASK) || !(status & RXBD_LAST) ||
		    pkt_len < ETH_HLEN || pkt_len > PKT_BUF_SIZE) {
			dma_sync_single_for_device(priv->dev,
						   priv->rx_dma[priv->rx_idx],
						   PKT_BUF_SIZE,
						   DMA_FROM_DEVICE);
			u64_stats_update_begin(&priv->rx_syncp);
			priv->rx_errors++;
			u64_stats_update_end(&priv->rx_syncp);
		} else {
			struct sk_buff *new_skb = napi_alloc_skb(napi, PKT_BUF_SIZE);
			dma_addr_t new_dma;

			if (new_skb) {
				new_dma = dma_map_single(priv->dev, new_skb->data,
							 PKT_BUF_SIZE,
							 DMA_FROM_DEVICE);
				if (likely(!dma_mapping_error(priv->dev, new_dma))) {
					dma_unmap_single(priv->dev,
							 priv->rx_dma[priv->rx_idx],
							 PKT_BUF_SIZE,
							 DMA_FROM_DEVICE);
					priv->rx_skbs[priv->rx_idx] = new_skb;
					priv->rx_dma[priv->rx_idx] = new_dma;
					bd->buf_lo = cpu_to_be32((u32)new_dma);

					skb_put(skb, pkt_len);
					skb->protocol = eth_type_trans(skb, ndev);
					napi_gro_receive(napi, skb);

					u64_stats_update_begin(&priv->rx_syncp);
					priv->rx_packets++;
					priv->rx_bytes += pkt_len;
					u64_stats_update_end(&priv->rx_syncp);
				} else {
					dev_kfree_skb_any(new_skb);
					dma_sync_single_for_device(priv->dev,
								   priv->rx_dma[priv->rx_idx],
								   PKT_BUF_SIZE,
								   DMA_FROM_DEVICE);
					u64_stats_update_begin(&priv->rx_syncp);
					priv->rx_dropped++;
					u64_stats_update_end(&priv->rx_syncp);
				}
			} else {
				dma_sync_single_for_device(priv->dev,
							   priv->rx_dma[priv->rx_idx],
							   PKT_BUF_SIZE,
							   DMA_FROM_DEVICE);
				u64_stats_update_begin(&priv->rx_syncp);
				priv->rx_dropped++;
				u64_stats_update_end(&priv->rx_syncp);
			}
		}

		/* Return BD to FMan */
		bd->len = 0;
		dma_wmb();
		WRITE_ONCE(bd->status, cpu_to_be16(RXBD_EMPTY));

		priv->rx_idx = (priv->rx_idx + 1) % RX_RING_SIZE;
		work_done++;
		if ((work_done & 7) == 0) {
			/* Order BD status writes before updating MURAM RXQD out offset */
			wmb();
			iowrite16be(priv->rx_idx * sizeof(struct fm_im_bd),
				    priv->rx_pram + IM_PRAM_RXQD + QD_OFFSET_OUT);
		}
	}

	if (work_done & 7) {
		/* Order BD status writes before updating MURAM RXQD out offset */
		wmb();
		iowrite16be(priv->rx_idx * sizeof(struct fm_im_bd),
			    priv->rx_pram + IM_PRAM_RXQD + QD_OFFSET_OUT);
	}

	if (work_done < budget)
		napi_complete_done(napi, work_done);

	return work_done;
}

static enum hrtimer_restart p1023_poll_timer_fn(struct hrtimer *timer)
{
	struct p1023_priv *priv = container_of(timer, struct p1023_priv, poll_timer);

	if (!priv->running)
		return HRTIMER_NORESTART;

	if (!(be16_to_cpu(READ_ONCE(priv->rx_bd[priv->rx_idx].status)) & RXBD_EMPTY) ||
	    priv->tx_dirty != priv->tx_idx) {
		priv->poll_ns = 100000; /* 100 us while active */
		napi_schedule(&priv->napi);
	} else if (priv->poll_ns < 2000000) {
		priv->poll_ns = min_t(u32, priv->poll_ns * 2, 2000000);
	}

	hrtimer_forward_now(timer, ns_to_ktime(priv->poll_ns));
	return HRTIMER_RESTART;
}

static int p1023_open(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct device_node *np = priv->dev->of_node;
	struct device_node *phy_np = NULL;
	struct phy_device *phydev = NULL;
	phy_interface_t phy_iface = PHY_INTERFACE_MODE_RGMII_ID;
	u32 val;
	int i, ret;

	if (priv->hw_wedged) {
		ret = p1023_fman_hw_init(priv, ndev->dev_addr, true);
		if (ret)
			return ret;
		priv->hw_wedged = false;
	}

	ret = p1023_graceful_stop_ports(priv);
	if (ret)
		return ret;

	ret = p1023_setup_rings_and_pram(priv);
	if (ret)
		return ret;

	/* Connect to DT phy-handle or fixed-link */
	if (np)
		of_get_phy_mode(np, &phy_iface);

	priv->last_link = 0;
	priv->last_speed = 0;
	priv->last_duplex = -1;
	priv->fixed_link = false;

	if (np && of_phy_is_fixed_link(np)) {
		ret = of_phy_register_fixed_link(np);
		if (ret) {
			netdev_err(ndev, "failed to register fixed-link: %d\n", ret);
			goto err_free_rings;
		}
		priv->fixed_link = true;
		phydev = of_phy_connect(ndev, np, p1023_adjust_link, 0, phy_iface);
		if (!phydev) {
			netdev_err(ndev, "could not connect to fixed-link PHY\n");
			ret = -ENODEV;
			goto err_dereg_fixed;
		}
	} else {
		if (np)
			phy_np = of_parse_phandle(np, "phy-handle", 0);
		if (!phy_np) {
			netdev_err(ndev, "missing phy-handle in device tree\n");
			ret = -ENODEV;
			goto err_free_rings;
		}
		phydev = of_phy_connect(ndev, phy_np, p1023_adjust_link,
					0, phy_iface);
		of_node_put(phy_np);
		if (!phydev) {
			netdev_err(ndev, "could not connect to PHY\n");
			ret = -ENODEV;
			goto err_free_rings;
		}
	}

	netdev_info(ndev, "connected to PHY %s (mode %s)\n",
		    phydev_name(phydev), phy_modes(phy_iface));

	p1023_program_mac_addr(priv, ndev->dev_addr);

	/* Accept all multicast & enable promiscuous so bridges/IPv6/ARP work */
	for (i = 0; i < 8; i++)
		iowrite32be(0xffffffffU, priv->dtsec0 + DTSEC_GADDR0 + i * 4);
	val = ioread32be(priv->dtsec0 + DTSEC_RCTRL);
	iowrite32be(val | DTSEC_RCTRL_PROM, priv->dtsec0 + DTSEC_RCTRL);

	/* Clear dTSEC pending error events */
	iowrite32be(0xffffffffU, priv->dtsec0 + DTSEC_IEVENT);

	/* Clear IM_MODE_GRACEFUL_STOP and enable BMI TX0 & RX0 */
	iowrite32be(IM_MODE_GBL, priv->tx_pram + IM_PRAM_MODE);
	iowrite32be(IM_MODE_GBL, priv->rx_pram + IM_PRAM_MODE);
	/* Ensure PRAM mode updates are visible before enabling BMI ports */
	mb();

	val = ioread32be(priv->bmi_tx0 + FMBM_TCFG);
	iowrite32be(val | FMBM_TCFG_IM | FMBM_TCFG_EN,
		    priv->bmi_tx0 + FMBM_TCFG);

	val = ioread32be(priv->bmi_rx0 + FMBM_RCFG);
	iowrite32be(val | FMBM_RCFG_IM | FMBM_RCFG_EN,
		    priv->bmi_rx0 + FMBM_RCFG);
	/* Ensure BMI ports are enabled before enabling dTSEC0 MAC */
	mb();

	/* Enable dTSEC0 RX & TX */
	val = DTSEC_MACCFG1_RX_EN | DTSEC_MACCFG1_TX_EN;
	iowrite32be(val, priv->dtsec0 + DTSEC_MACCFG1);
	/* Ensure MAC enable write completes before starting NAPI/queue */
	mb();

	priv->poll_ns = 100000;
	priv->running = true;
	napi_enable(&priv->napi);
	phy_start(phydev);
	netif_start_queue(ndev);
	hrtimer_start(&priv->poll_timer, ns_to_ktime(priv->poll_ns), HRTIMER_MODE_REL);

	netdev_info(ndev, "P1023 FMan IM up (MAC %pM, phy=%s)\n",
		    ndev->dev_addr, phydev_name(phydev));
	return 0;

err_dereg_fixed:
	if (priv->fixed_link) {
		of_phy_deregister_fixed_link(np);
		priv->fixed_link = false;
	}
err_free_rings:
	p1023_free_ring_skbs(priv);
	return ret;
}

static int p1023_stop(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);

	priv->running = false;
	netif_stop_queue(ndev);
	hrtimer_cancel(&priv->poll_timer);
	napi_disable(&priv->napi);

	if (ndev->phydev) {
		phy_stop(ndev->phydev);
		phy_disconnect(ndev->phydev);
	}
	if (priv->fixed_link && priv->dev->of_node) {
		of_phy_deregister_fixed_link(priv->dev->of_node);
		priv->fixed_link = false;
	}

	if (!p1023_graceful_stop_ports(priv))
		p1023_free_ring_skbs(priv);

	return 0;
}

static netdev_tx_t p1023_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	unsigned long flags;
	struct fm_im_bd *bd;
	dma_addr_t dma;
	u16 idx, next_idx;
	u32 pkt_len;

	if (skb->len > PKT_BUF_SIZE) {
		dev_kfree_skb_any(skb);
		atomic_long_inc(&priv->tx_dropped);
		return NETDEV_TX_OK;
	}

	if (skb_padto(skb, ETH_ZLEN)) {
		atomic_long_inc(&priv->tx_dropped);
		return NETDEV_TX_OK;
	}
	pkt_len = max_t(u16, skb->len, ETH_ZLEN);

	dma = dma_map_single(priv->dev, skb->data, pkt_len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		dev_kfree_skb_any(skb);
		atomic_long_inc(&priv->tx_dropped);
		return NETDEV_TX_OK;
	}

	spin_lock_irqsave(&priv->tx_lock, flags);
	p1023_reclaim_tx(priv);

	idx = priv->tx_idx;
	next_idx = (idx + 1) % TX_RING_SIZE;

	if (next_idx == priv->tx_dirty ||
	    (be16_to_cpu(READ_ONCE(priv->tx_bd[idx].status)) & TXBD_READY) ||
	    (be16_to_cpu(READ_ONCE(priv->tx_bd[next_idx].status)) & TXBD_READY)) {
		netif_stop_queue(ndev);
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		dma_unmap_single(priv->dev, dma, pkt_len, DMA_TO_DEVICE);
		return NETDEV_TX_BUSY;
	}

	priv->tx_skbs[idx] = skb;
	priv->tx_dma[idx] = dma;
	priv->tx_dma_len[idx] = pkt_len;

	bd = &priv->tx_bd[idx];
	bd->buf_hi = 0;
	bd->buf_lo = cpu_to_be32((u32)dma);
	dma_wmb();

	/* Write status (READY | LAST) and length atomically as 32-bit word */
	WRITE_ONCE(*(u32 *)bd,
		   cpu_to_be32(((u32)(TXBD_READY | TXBD_LAST) << 16) | pkt_len));
	/* Order TX BD ownership write before notifying MURAM TXQD in offset */
	wmb();

	priv->tx_idx = next_idx;
	iowrite16be(next_idx * sizeof(struct fm_im_bd),
		    priv->tx_pram + IM_PRAM_TXQD + QD_OFFSET_IN);
	/* Ensure doorbell write is posted before releasing tx_lock */
	mb();

	priv->poll_ns = 100000;
	u64_stats_update_begin(&priv->tx_syncp);
	priv->tx_packets++;
	priv->tx_bytes += skb->len;
	u64_stats_update_end(&priv->tx_syncp);

	if (((next_idx + 1) % TX_RING_SIZE) == priv->tx_dirty)
		netif_stop_queue(ndev);

	spin_unlock_irqrestore(&priv->tx_lock, flags);
	return NETDEV_TX_OK;
}

static int p1023_set_mac_address(struct net_device *ndev, void *p)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	int ret = eth_mac_addr(ndev, p);

	if (ret == 0)
		p1023_program_mac_addr(priv, ndev->dev_addr);
	return ret;
}

static void p1023_get_stats64(struct net_device *ndev,
			      struct rtnl_link_stats64 *stats)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	u64 rx_packets, rx_bytes, rx_errors, rx_dropped;
	u64 tx_packets, tx_bytes;
	unsigned int start;

	do {
		start = u64_stats_fetch_begin(&priv->rx_syncp);
		rx_packets = priv->rx_packets;
		rx_bytes = priv->rx_bytes;
		rx_errors = priv->rx_errors;
		rx_dropped = priv->rx_dropped;
	} while (u64_stats_fetch_retry(&priv->rx_syncp, start));

	do {
		start = u64_stats_fetch_begin(&priv->tx_syncp);
		tx_packets = priv->tx_packets;
		tx_bytes = priv->tx_bytes;
	} while (u64_stats_fetch_retry(&priv->tx_syncp, start));

	stats->rx_packets = rx_packets;
	stats->rx_bytes = rx_bytes;
	stats->rx_errors = rx_errors;
	stats->rx_dropped = rx_dropped;
	stats->tx_packets = tx_packets;
	stats->tx_bytes = tx_bytes;
	stats->tx_dropped = (u64)atomic_long_read(&priv->tx_dropped);
}

static void p1023_set_rx_mode(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	u32 rctrl = ioread32be(priv->dtsec0 + DTSEC_RCTRL);

	rctrl |= DTSEC_RCTRL_PROM;
	iowrite32be(rctrl, priv->dtsec0 + DTSEC_RCTRL);
}

static const struct net_device_ops p1023_netdev_ops = {
	.ndo_open		= p1023_open,
	.ndo_stop		= p1023_stop,
	.ndo_start_xmit		= p1023_start_xmit,
	.ndo_set_mac_address	= p1023_set_mac_address,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_get_stats64	= p1023_get_stats64,
	.ndo_set_rx_mode	= p1023_set_rx_mode,
};

static int p1023_fman_im_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct net_device *ndev;
	struct p1023_priv *priv;
	int ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ndev = alloc_etherdev(sizeof(*priv));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, dev);
	platform_set_drvdata(pdev, ndev);

	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev = dev;
	spin_lock_init(&priv->tx_lock);
	u64_stats_init(&priv->rx_syncp);
	u64_stats_init(&priv->tx_syncp);
	atomic_long_set(&priv->tx_dropped, 0);

	priv->fman = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->fman)) {
		ret = PTR_ERR(priv->fman);
		goto err_free_ndev;
	}

	priv->muram = priv->fman + FM_MURAM_OFF;
	priv->bmi_rx0 = priv->fman + FM_BMI_RX0_OFF;
	priv->bmi_tx0 = priv->fman + FM_BMI_TX0_OFF;
	priv->dtsec0 = priv->fman + FM_DTSEC0_OFF;

	priv->rx_pram_off = FM_RX_PRAM_OFF;
	priv->tx_pram_off = FM_TX_PRAM_OFF;
	priv->rx_pram = priv->muram + priv->rx_pram_off;
	priv->tx_pram = priv->muram + priv->tx_pram_off;

	/* Resolve MAC address from DT/NVMEM, falling back to HW regs or random */
	ret = of_get_ethdev_address(dev->of_node, ndev);
	if (ret == -EPROBE_DEFER)
		goto err_free_ndev;
	if (ret) {
		u8 mac[ETH_ALEN];

		p1023_read_hw_mac(priv, mac);
		if (is_valid_ether_addr(mac))
			eth_hw_addr_set(ndev, mac);
		else
			eth_hw_addr_random(ndev);
	}

	ret = p1023_load_ucode(priv);
	if (ret)
		goto err_free_ndev;

	/* Perform full FMan v2 + Microcode + MURAM + BMI + dTSEC0 init */
	ret = p1023_fman_hw_init(priv, ndev->dev_addr, false);
	if (ret)
		goto err_free_ndev;

	/* Allocate DMA coherent descriptor rings */
	priv->rx_bd = dma_alloc_coherent(dev,
					 RX_RING_SIZE * sizeof(struct fm_im_bd),
					 &priv->rx_bd_dma, GFP_KERNEL);
	priv->tx_bd = dma_alloc_coherent(dev,
					 TX_RING_SIZE * sizeof(struct fm_im_bd),
					 &priv->tx_bd_dma, GFP_KERNEL);
	if (!priv->rx_bd || !priv->tx_bd) {
		ret = -ENOMEM;
		goto err_dma;
	}

	ndev->netdev_ops = &p1023_netdev_ops;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = ETH_DATA_LEN;

	netif_napi_add(ndev, &priv->napi, p1023_napi_poll);
	hrtimer_setup(&priv->poll_timer, p1023_poll_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	ret = register_netdev(ndev);
	if (ret)
		goto err_napi;

	dev_info(dev, "registered %s (MAC %pM, iram_ready=0x%08x, fpm_rcr=0x%08x)\n",
		 ndev->name, ndev->dev_addr,
		 ioread32be(priv->fman + FM_IRAM_OFF + IRAM_READY_REG),
		 ioread32be(priv->fman + FM_FPM_OFF + 0x70));
	return 0;

err_napi:
	netif_napi_del(&priv->napi);
err_dma:
	if (priv->tx_bd)
		dma_free_coherent(dev, TX_RING_SIZE * sizeof(struct fm_im_bd),
				  priv->tx_bd, priv->tx_bd_dma);
	if (priv->rx_bd)
		dma_free_coherent(dev, RX_RING_SIZE * sizeof(struct fm_im_bd),
				  priv->rx_bd, priv->rx_bd_dma);
err_free_ndev:
	free_netdev(ndev);
	return ret;
}

static void p1023_fman_im_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct p1023_priv *priv = netdev_priv(ndev);

	unregister_netdev(ndev);
	netif_napi_del(&priv->napi);

	if (!priv->hw_wedged) {
		p1023_free_ring_skbs(priv);
		dma_free_coherent(&pdev->dev,
				  TX_RING_SIZE * sizeof(struct fm_im_bd),
				  priv->tx_bd, priv->tx_bd_dma);
		dma_free_coherent(&pdev->dev,
				  RX_RING_SIZE * sizeof(struct fm_im_bd),
				  priv->rx_bd, priv->rx_bd_dma);
	}

	free_netdev(ndev);
}

static const struct of_device_id p1023_fman_im_of_match[] = {
	{ .compatible = "fsl,p1023-fman-im" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, p1023_fman_im_of_match);

static struct platform_driver p1023_fman_im_driver = {
	.probe	= p1023_fman_im_probe,
	.remove	= p1023_fman_im_remove,
	.driver	= {
		.name		= DRV_NAME,
		.of_match_table	= p1023_fman_im_of_match,
	},
};

module_platform_driver(p1023_fman_im_driver);

MODULE_AUTHOR("Leif Davisson");
MODULE_DESCRIPTION("Freescale QorIQ P1023 FMan v2 Independent Mode Ethernet Driver");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(P1023_FMAN_UCODE_FW);
