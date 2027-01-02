// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * sc14441_boot - boot loader for the SC14441 DECT/analog front-end chip of
 * the AVM FRITZ!Box Fon WLAN 7360 SL.
 *
 * The chip is connected to the USIF block of the Lantiq xRX200 SoC, which
 * is used here as a simple polled UART. After a reset the mask ROM of the
 * chip accepts a small first stage loader, which in turn receives the
 * second stage firmware. Once running, the chip provides the TDM clocks,
 * the codec and the line interface of the analog telephone port. The radio
 * part of the chip is never started by this driver.
 *
 * Both firmware files are vendor property and are not distributed; they
 * are loaded with request_firmware(). Unit specific calibration values
 * are read from an NVMEM cell in the boot loader partition and patched
 * into the second stage image before the upload.
 *
 * The register behaviour and the upload protocol were determined by
 * analysing the vendor firmware for interoperability; no vendor code is
 * used.
 */

#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/hex.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "avm_fon.h"

/* -- begin: hardware independent helpers (also built by the host test) -- */

#define SC_FW_MAX_TEXT		0x60000	/* largest accepted Intel HEX file */
#define SC_FW_MAX_IMAGE		0x30005	/* largest image accepted by the chip */
#define SC_FIRST_HDR		2	/* first stage: payload length, LE16 */
#define SC_SECOND_HDR		4	/* second stage: segment bytes, BE32 */
#define SC_SEG_HDR		8	/* segment: address BE32, length BE32 */

#define SC_TAG_MODE		7	/* operating mode tag in the firmware */
#define SC_TAG_MODE_VAL		0x01	/* base station with analog port */
#define SC_CAL_VERSION		2
#define SC_CAL_TYPE		1
#define SC_CAL_HDR		4	/* version, type, list length BE16 */
#define SC_CAL_NTAGS		4	/* tags 1..4 are taken from the cell */

struct sc_cal {
	const u8 *val[SC_CAL_NTAGS + 1];	/* indexed by tag number */
	u8 len[SC_CAL_NTAGS + 1];
};

static u8 sc_xor8(const u8 *p, size_t n)
{
	u8 x = 0;

	while (n--)
		x ^= *p++;
	return x;
}

static int sc_hex_byte(const u8 *p)
{
	int hi = hex_to_bin(p[0]);
	int lo = hex_to_bin(p[1]);

	if (hi < 0 || lo < 0)
		return -1;
	return (hi << 4) | lo;
}

/*
 * Convert an Intel HEX file into the image format of the upload protocol.
 *
 * First stage (@segmented false): payload length LE16, payload, XOR8.
 * Record addresses are ignored, the data is concatenated.
 * Second stage (@segmented true): length BE32 of the segment list, the
 * segments (address BE32, length BE32, data), XOR8 over the segment list.
 * A new segment starts whenever the record address is not contiguous.
 *
 * With @out == NULL only the image size is computed. Returns 0 and the
 * size in @img_len, -EINVAL for malformed input (@line is the record
 * number), -EFBIG if the input or the image is too large.
 */
static int sc_ihex_to_image(const u8 *txt, size_t len, bool segmented,
			    u8 *out, size_t cap, size_t *img_len,
			    unsigned int *line)
{
	size_t hdr = segmented ? SC_SECOND_HDR : SC_FIRST_HDR;
	size_t limit = out ? cap : SC_FW_MAX_IMAGE;
	size_t i = 0, pos = hdr, seg_hdr = 0;
	u32 upper = 0, seg_len = 0;
	u64 expect = 0;
	bool have_seg = false, eof = false;

	*line = 0;
	*img_len = 0;
	if (len > SC_FW_MAX_TEXT || limit > SC_FW_MAX_IMAGE)
		return -EFBIG;

	while (i < len && !eof) {
		int n, ah, al, type, b, k;
		unsigned int sum;
		u64 addr;

		if (txt[i] == '\r' || txt[i] == '\n' ||
		    txt[i] == ' ' || txt[i] == '\t') {
			i++;
			continue;
		}
		if (txt[i] != ':')
			return -EINVAL;
		i++;
		(*line)++;
		if (len - i < 10)
			return -EINVAL;
		n = sc_hex_byte(txt + i);
		ah = sc_hex_byte(txt + i + 2);
		al = sc_hex_byte(txt + i + 4);
		type = sc_hex_byte(txt + i + 6);
		if (n < 0 || ah < 0 || al < 0 || type < 0)
			return -EINVAL;
		i += 8;
		if ((len - i) / 2 < (size_t)n + 1)
			return -EINVAL;
		sum = n + ah + al + type;
		for (k = 0; k <= n; k++) {
			b = sc_hex_byte(txt + i + 2 * k);
			if (b < 0)
				return -EINVAL;
			sum += b;
		}
		if (sum & 0xff)
			return -EINVAL;

		switch (type) {
		case 0:			/* data */
			if (!n)
				break;
			addr = (u64)upper + ((ah << 8) | al);
			if (addr + n - 1 > 0xffffffffULL)
				return -EINVAL;
			if (segmented && (!have_seg || addr != expect)) {
				if (limit - pos < SC_SEG_HDR + 1)
					return -EFBIG;
				if (out && have_seg)
					put_unaligned_be32(seg_len,
							   out + seg_hdr + 4);
				seg_hdr = pos;
				if (out)
					put_unaligned_be32((u32)addr,
							   out + seg_hdr);
				pos += SC_SEG_HDR;
				seg_len = 0;
				have_seg = true;
			}
			if (limit - pos < (size_t)n + 1)
				return -EFBIG;
			for (k = 0; k < n; k++) {
				b = sc_hex_byte(txt + i + 2 * k);
				if (out)
					out[pos] = b;
				pos++;
			}
			expect = addr + n;
			seg_len += n;
			break;
		case 1:			/* end of file */
			if (n)
				return -EINVAL;
			eof = true;
			break;
		case 4:			/* extended linear address */
			if (n != 2)
				return -EINVAL;
			upper = (u32)((sc_hex_byte(txt + i) << 8) |
				      sc_hex_byte(txt + i + 2)) << 16;
			break;
		case 5:			/* start linear address, unused */
			if (n != 4)
				return -EINVAL;
			break;
		default:
			return -EINVAL;
		}
		i += 2 * (size_t)n + 2;
	}
	if (!eof)
		return -EINVAL;
	if (pos == hdr)
		return -EINVAL;
	if (!segmented && pos - hdr > 0xffff)
		return -EFBIG;

	if (out) {
		if (segmented) {
			if (have_seg)
				put_unaligned_be32(seg_len, out + seg_hdr + 4);
			put_unaligned_be32(pos - hdr, out);
		} else {
			put_unaligned_le16(pos - hdr, out);
		}
		out[pos] = sc_xor8(out + hdr, pos - hdr);
	}
	*img_len = pos + 1;
	return 0;
}

/*
 * Find chip address @addr in a second stage image. Returns the offset of
 * the byte in @img if @need bytes from there lie in one segment, else 0
 * (offset 0 is never payload).
 */
static size_t sc_image_find(const u8 *img, size_t img_len, u32 addr,
			    u32 need)
{
	size_t off = SC_SECOND_HDR, end;
	u32 total;

	if (img_len < SC_SECOND_HDR + 1)
		return 0;
	total = get_unaligned_be32(img);
	if (total > img_len - SC_SECOND_HDR - 1)
		return 0;
	end = SC_SECOND_HDR + (size_t)total;
	while (end - off >= SC_SEG_HDR) {
		u32 a = get_unaligned_be32(img + off);
		u32 l = get_unaligned_be32(img + off + 4);

		off += SC_SEG_HDR;
		if (l > end - off)
			return 0;
		if (l >= need && addr >= a && addr - a <= l - need)
			return off + (addr - a);
		off += l;
	}
	return 0;
}

/*
 * Replace the value of @tag in the TLV list {tag, len, value} at @area.
 * The list ends with tag 0 or at @size. With @val == NULL the tag is only
 * checked. Returns -ENOENT if the tag is missing, -EINVAL on a length
 * mismatch.
 */
static int sc_tlv_replace(u8 *area, size_t size, u8 tag, const u8 *val,
			  u8 vlen)
{
	size_t i = 0;

	while (size - i >= 2) {
		u8 t = area[i], l = area[i + 1];

		if (!t || l > size - i - 2)
			break;
		if (t == tag) {
			if (l != vlen)
				return -EINVAL;
			if (val)
				memcpy(area + i + 2, val, l);
			return 0;
		}
		i += 2 + (size_t)l;
	}
	return -ENOENT;
}

/*
 * Parse the calibration record: version, type, length BE16 of the TLV
 * list, TLV list {tag, len, value}. Tags 2..4 (analog calibration) are
 * mandatory, tag 1 (radio identity) is optional, others are ignored.
 */
static int sc_cal_parse(const u8 *cell, size_t size, struct sc_cal *cal)
{
	size_t i = SC_CAL_HDR, end;
	unsigned int t;

	memset(cal, 0, sizeof(*cal));
	if (size < SC_CAL_HDR)
		return -ENODATA;
	if (cell[0] != SC_CAL_VERSION || cell[1] != SC_CAL_TYPE)
		return -EINVAL;
	end = get_unaligned_be16(cell + 2);
	if (!end || end > size - SC_CAL_HDR)
		return -EINVAL;
	end += SC_CAL_HDR;
	while (i < end) {
		u8 l;

		if (end - i < 2)
			return -EINVAL;
		t = cell[i];
		l = cell[i + 1];
		i += 2;
		if (!t || !l || l > end - i)
			return -EINVAL;
		if (t <= SC_CAL_NTAGS) {
			if (cal->val[t])
				return -EINVAL;
			cal->val[t] = cell + i;
			cal->len[t] = l;
		}
		i += l;
	}
	for (t = 2; t <= SC_CAL_NTAGS; t++)
		if (!cal->val[t])
			return -ENODATA;
	return 0;
}

/*
 * Patch a second stage image: the address 0 of the chip holds a pointer
 * LE32 and a size LE16 of the parameter area, a TLV list. The values from
 * @cal (may be NULL) replace the defaults only if all of them fit, the
 * operating mode tag is always set. @cal_done tells whether @cal was
 * applied. Returns -ENOENT if the image has no usable parameter area.
 */
static int sc_fw_patch(u8 *img, size_t img_len, const struct sc_cal *cal,
		       bool *cal_done)
{
	static const u8 mode = SC_TAG_MODE_VAL;
	size_t ptr, off, size;
	unsigned int t;
	u32 total;
	int ret;

	*cal_done = false;
	ptr = sc_image_find(img, img_len, 0, 6);
	if (!ptr)
		return -ENOENT;
	size = get_unaligned_le16(img + ptr + 4);
	off = sc_image_find(img, img_len, get_unaligned_le32(img + ptr), size);
	if (!off || !size)
		return -ENOENT;

	ret = sc_tlv_replace(img + off, size, SC_TAG_MODE, NULL, 1);
	if (ret)
		return -ENOENT;
	if (cal) {
		*cal_done = true;
		for (t = 1; t <= SC_CAL_NTAGS; t++)
			if (cal->val[t] &&
			    sc_tlv_replace(img + off, size, t, NULL, cal->len[t]))
				*cal_done = false;
		for (t = 1; *cal_done && t <= SC_CAL_NTAGS; t++)
			if (cal->val[t])
				sc_tlv_replace(img + off, size, t, cal->val[t],
					       cal->len[t]);
	}
	sc_tlv_replace(img + off, size, SC_TAG_MODE, &mode, 1);
	total = get_unaligned_be32(img);
	img[SC_SECOND_HDR + total] = sc_xor8(img + SC_SECOND_HDR, total);
	return 0;
}

/* -- end: hardware independent helpers -- */

/*
 * USIF registers. The SoC bus is big endian and the kernel is built with
 * CONFIG_SWAP_IO_SPACE, so readl()/writel() would swap the bytes: all
 * accesses use __raw_readl()/__raw_writel().
 * Reading CLC, or RXD while the receive FIFO is empty, stalls the bus.
 * CLC and CLC_CNT are only written, RXD is read only after a receive
 * request in RIS.
 */
#define USIF_CLC		0x000
#define  USIF_CLC_RUN		0x1
#define  USIF_CLC_CFG		0x2
#define  USIF_CLC_MOD_EN	0x4
#define USIF_CLC_CNT		0x004
#define  USIF_CLC_CNT_DIV1	0x101	/* RMC = ORMC = 1 */
#define USIF_CLC_STAT		0x008
#define  USIF_CLC_STAT_MODEN	BIT(1)
#define  USIF_CLC_STAT_CFG_DONE	0x1c2
#define  USIF_CLC_STAT_RUN_DONE	0x1c3
#define USIF_DPLUS_CTRL		0x02c
#define  USIF_DPLUS_CTRL_VAL	0x80ff80
#define USIF_FIFO_CFG		0x030
#define  USIF_FIFO_CFG_VAL	0x88aa	/* 4 word bursts, flow ctrl, swap */
#define USIF_FIFO_CTRL		0x034
#define  USIF_FIFO_CTRL_RX_AR	0x40
#define USIF_MRPS_CTRL		0x038
#define USIF_FIFO_STAT		0x044
#define  USIF_FIFO_STAT_TXFFS	GENMASK(23, 16)
#define USIF_TXD_SB		0x048
#define  USIF_TXD_SB_ONE	0x90	/* one valid byte, last word */
#define USIF_RXD_SB		0x04c
#define  USIF_RXD_SB_EMPTY	BIT(31)
#define  USIF_RXD_SB_RME	BIT(7)
#define  USIF_RXD_SB_BE		GENMASK(5, 4)
#define USIF_RIS		0x080
#define  USIF_RIS_LSREQ		BIT(0)	/* partial word */
#define  USIF_RIS_SREQ		BIT(1)	/* one word */
#define  USIF_RIS_LBREQ		BIT(2)	/* three words and a partial one */
#define  USIF_RIS_BREQ		BIT(3)	/* four words */
#define  USIF_RIS_RX_ERR	0x19000	/* overflow, parity, framing */
#define USIF_IMSC		0x084
#define USIF_ICR		0x098
#define  USIF_ICR_ALL		0xffbbfbaf
#define USIF_MODE_CFG		0x110
#define  USIF_MODE_UART		0x10006	/* TX and RX enabled, master */
#define USIF_PRTC_CFG		0x114
#define  USIF_PRTC_8N1		0x8
#define USIF_FDIV_CFG		0x140
#define USIF_BC_CFG		0x144
#define USIF_ICTMO_CFG		0x148
#define USIF_TXD		0x40000
#define USIF_RXD		0x80000

/* upload protocol */
#define SC_SOH			0x01
#define SC_STX			0x02
#define SC_ACK			0x06
#define SC_NAK			0x15

#define SC_RESET_MS		10
#define SC_RESET_RELEASE_MS	15
#define SC_RX_TIMEOUT_MS	500
#define SC_RX_GAP_MS		10	/* pause after each received byte */
#define SC_STX_TRIES		5
#define SC_FIRST_RETRIES	16
#define SC_FIRST_SLOW_MIN	11	/* slow boot mode while retries >= */
#define SC_SECOND_RETRIES	5
#define SC_SECOND_DELAY_MS	50
#define SC_PAIR_TRIES		3
#define SC_SETTLE_MS		2000
#define SC_CLC_TIMEOUT_US	100
#define SC_TX_TIMEOUT_US	20000

#define SC_BAUD_SLOW		9600
#define SC_BAUD_FAST		115200
#define SC_BAUD_SECOND		230400

struct sc_baud {
	unsigned int rate;
	u16 inc, dec, bc, ictmo;
};

/* fractional divider settings for the 100 MHz USIF kernel clock */
static const struct sc_baud sc_bauds[] = {
	{ SC_BAUD_SLOW,     1,  92,  6,   5 },
	{ SC_BAUD_FAST,    75, 238, 12,  58 },
	{ SC_BAUD_SECOND, 150, 163, 12, 116 },
};

struct sc14441 {
	struct device *dev;
	void __iomem *base;
	struct pinctrl *pctl;
	struct pinctrl_state *pins_default;
	struct pinctrl_state *pins_idle;
	struct gpio_desc *reset;
	struct nvmem_cell *cal_cell;
	const char *fw_name[2];
	struct work_struct work;
	struct list_head node;
	atomic_t state;
	bool stop;
	bool usif_on;
	u8 rxq[16];
	unsigned int rxq_n;
	unsigned int rxq_i;
};

static LIST_HEAD(sc14441_list);
static DEFINE_SPINLOCK(sc14441_lock);

static u32 sc_rd(struct sc14441 *sc, u32 off)
{
	return __raw_readl(sc->base + off);
}

static void sc_wr(struct sc14441 *sc, u32 off, u32 val)
{
	__raw_writel(val, sc->base + off);
	wmb();	/* keep the register writes ordered on the bus */
}

static bool sc_stopped(struct sc14441 *sc)
{
	return READ_ONCE(sc->stop);
}

static int sc_sleep(struct sc14441 *sc, unsigned int ms)
{
	while (ms) {
		unsigned int step = min(ms, 100U);

		if (sc_stopped(sc))
			return -EINTR;
		msleep(step);
		ms -= step;
	}
	return sc_stopped(sc) ? -EINTR : 0;
}

/* CLC writes need a preceding register read (hardware workaround) */
static void sc_clc_write(struct sc14441 *sc, u32 val)
{
	(void)sc_rd(sc, USIF_MODE_CFG);
	sc_wr(sc, USIF_CLC, val);
}

static int sc_clc_wait(struct sc14441 *sc, u32 mask)
{
	u32 stat;

	return read_poll_timeout_atomic(sc_rd, stat, (stat & mask) == mask,
					1, SC_CLC_TIMEOUT_US, false,
					sc, USIF_CLC_STAT);
}

static int sc_usif_enable(struct sc14441 *sc)
{
	sc_wr(sc, USIF_CLC_CNT, USIF_CLC_CNT_DIV1);
	sc_clc_write(sc, USIF_CLC_MOD_EN);
	udelay(10);
	if (!(sc_rd(sc, USIF_CLC_STAT) & USIF_CLC_STAT_MODEN))
		return -EIO;
	sc->usif_on = true;
	return 0;
}

static void sc_usif_disable(struct sc14441 *sc)
{
	if (!sc->usif_on)
		return;
	sc_wr(sc, USIF_IMSC, 0);
	sc_wr(sc, USIF_ICR, USIF_ICR_ALL);
	sc_clc_write(sc, USIF_CLC_CFG);
	sc_clc_wait(sc, USIF_CLC_STAT_CFG_DONE);
	sc->usif_on = false;
}

static int sc_usif_setup(struct sc14441 *sc, unsigned int rate)
{
	const struct sc_baud *b = NULL;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sc_bauds); i++)
		if (sc_bauds[i].rate == rate)
			b = &sc_bauds[i];
	if (!b)
		return -EINVAL;

	sc_wr(sc, USIF_CLC_CNT, USIF_CLC_CNT_DIV1);
	sc_clc_write(sc, USIF_CLC_CFG);
	ret = sc_clc_wait(sc, USIF_CLC_STAT_CFG_DONE);
	if (ret)
		return ret;
	sc_wr(sc, USIF_IMSC, 0);
	sc_wr(sc, USIF_ICR, USIF_ICR_ALL);
	sc_wr(sc, USIF_MODE_CFG, USIF_MODE_UART);
	sc_wr(sc, USIF_PRTC_CFG, USIF_PRTC_8N1);
	sc_wr(sc, USIF_FDIV_CFG, (b->inc & 0x1ff) | ((u32)b->dec << 16));
	sc_wr(sc, USIF_BC_CFG, b->bc);
	sc_wr(sc, USIF_ICTMO_CFG, b->ictmo);
	sc_wr(sc, USIF_FIFO_CFG, USIF_FIFO_CFG_VAL);
	sc_wr(sc, USIF_FIFO_CTRL, USIF_FIFO_CTRL_RX_AR);
	sc_clc_write(sc, USIF_CLC_RUN);
	ret = sc_clc_wait(sc, USIF_CLC_STAT_RUN_DONE);
	if (ret)
		return ret;
	sc_wr(sc, USIF_MRPS_CTRL, 0);
	sc_wr(sc, USIF_TXD_SB, 0);
	sc_wr(sc, USIF_DPLUS_CTRL, USIF_DPLUS_CTRL_VAL);
	sc->rxq_n = 0;
	sc->rxq_i = 0;
	return 0;
}

static int sc_tx(struct sc14441 *sc, u8 c)
{
	u32 stat;
	int ret;

	ret = read_poll_timeout_atomic(sc_rd, stat,
				       !(stat & USIF_FIFO_STAT_TXFFS),
				       1, SC_TX_TIMEOUT_US, false,
				       sc, USIF_FIFO_STAT);
	if (ret)
		return ret;
	sc_wr(sc, USIF_TXD_SB, USIF_TXD_SB_ONE);
	sc_wr(sc, USIF_TXD, (u32)c << 24);
	return 0;
}

static void sc_rx_push(struct sc14441 *sc, u32 w, unsigned int nbytes)
{
	unsigned int k;

	for (k = 0; k < nbytes && sc->rxq_n < sizeof(sc->rxq); k++)
		sc->rxq[sc->rxq_n++] = w >> (24 - 8 * k);
}

/*
 * Move received bytes into the queue. RXD holds up to four bytes per word,
 * first byte in the most significant position, and may only be read when
 * a receive request in RIS says how many words are there.
 */
static unsigned int sc_rx_fill(struct sc14441 *sc)
{
	unsigned int words, i, cnt;
	u32 ris, sb, clr;
	bool partial;

	ris = sc_rd(sc, USIF_RIS);
	if (ris & USIF_RIS_RX_ERR)
		sc_wr(sc, USIF_ICR, ris & USIF_RIS_RX_ERR);
	sb = sc_rd(sc, USIF_RXD_SB);
	if (sb & USIF_RXD_SB_EMPTY)
		return 0;
	ris = sc_rd(sc, USIF_RIS);
	if (ris & USIF_RIS_BREQ) {
		words = 4;
		partial = false;
		clr = USIF_RIS_BREQ;
	} else if (ris & USIF_RIS_LBREQ) {
		words = 3;
		partial = true;
		clr = USIF_RIS_LBREQ;
	} else if (ris & USIF_RIS_SREQ) {
		words = 1;
		partial = false;
		clr = USIF_RIS_SREQ;
	} else if (ris & USIF_RIS_LSREQ) {
		words = 0;
		partial = true;
		clr = USIF_RIS_LSREQ;
	} else {
		return 0;
	}

	sc->rxq_n = 0;
	sc->rxq_i = 0;
	for (i = 0; i < words; i++)
		sc_rx_push(sc, sc_rd(sc, USIF_RXD), 4);
	if (partial) {
		cnt = 0;
		sb = sc_rd(sc, USIF_RXD_SB);
		if (sb & USIF_RXD_SB_RME) {
			cnt = (sb & USIF_RXD_SB_BE) >> 4;
			if (!cnt)
				cnt = 4;
		}
		sc_rx_push(sc, sc_rd(sc, USIF_RXD), cnt);
	}
	sc_wr(sc, USIF_ICR, clr);
	return sc->rxq_n;
}

/* one byte without waiting, -EAGAIN if none */
static int sc_rx_poll(struct sc14441 *sc)
{
	if (sc->rxq_i >= sc->rxq_n && !sc_rx_fill(sc))
		return -EAGAIN;
	msleep(SC_RX_GAP_MS);
	return sc->rxq[sc->rxq_i++];
}

static int sc_rx(struct sc14441 *sc, unsigned int timeout_ms)
{
	ktime_t end = ktime_add_ms(ktime_get(), timeout_ms);
	int c;

	for (;;) {
		if (sc_stopped(sc))
			return -EINTR;
		c = sc_rx_poll(sc);
		if (c >= 0)
			return c;
		if (ktime_after(ktime_get(), end))
			return -ETIMEDOUT;
		usleep_range(200, 500);
	}
}

/*
 * Reset the chip. In slow boot mode the RX line is held low while the
 * reset is released, which makes the mask ROM talk at 9600 baud.
 */
static int sc_chip_reset(struct sc14441 *sc, bool slow)
{
	struct gpio_desc *rx = NULL;
	int ret, ret2;

	if (slow) {
		ret = pinctrl_select_state(sc->pctl, sc->pins_idle);
		if (ret)
			return ret;
		rx = gpiod_get(sc->dev, "avm,rx", GPIOD_OUT_LOW);
		if (IS_ERR(rx)) {
			ret = PTR_ERR(rx);
			pinctrl_select_state(sc->pctl, sc->pins_default);
			return ret;
		}
	}
	gpiod_set_value_cansleep(sc->reset, 1);
	msleep(SC_RESET_MS);
	ret = sc_usif_setup(sc, slow ? SC_BAUD_SLOW : SC_BAUD_FAST);
	gpiod_set_value_cansleep(sc->reset, 0);
	msleep(SC_RESET_RELEASE_MS);
	if (rx) {
		gpiod_direction_input(rx);
		gpiod_put(rx);
		ret2 = pinctrl_select_state(sc->pctl, sc->pins_default);
		if (!ret)
			ret = ret2;
	}
	return ret;
}

enum sc_ld_state { SC_LD_RESET, SC_LD_WAIT_STX, SC_LD_WAIT_ACK, SC_LD_SEND };

static int sc_send_header(struct sc14441 *sc, const u8 *img, size_t n)
{
	size_t i;
	int ret;

	ret = sc_tx(sc, SC_SOH);
	for (i = 0; !ret && i < n; i++)
		ret = sc_tx(sc, img[i]);
	return ret;
}

/*
 * Upload one image. The first stage is sent to the mask ROM after a chip
 * reset, the second stage to the running first stage at a higher rate.
 * Both answer STX when ready, ACK the header and return the XOR8 of the
 * payload, which is confirmed with ACK.
 */
static int sc_upload(struct sc14441 *sc, const u8 *img, size_t len,
		     bool first)
{
	size_t hdr = first ? SC_FIRST_HDR : SC_SECOND_HDR;
	int retries = first ? SC_FIRST_RETRIES : SC_SECOND_RETRIES;
	enum sc_ld_state st = SC_LD_RESET;
	bool stx_in_ack = false;
	size_t idx = 0;
	int c, i, ret;

	while (retries > 0) {
		if (sc_stopped(sc))
			return -EINTR;
		switch (st) {
		case SC_LD_RESET:
			if (first) {
				ret = sc_chip_reset(sc,
						    retries >= SC_FIRST_SLOW_MIN);
			} else {
				ret = sc_sleep(sc, SC_SECOND_DELAY_MS);
				if (!ret)
					ret = sc_usif_setup(sc, SC_BAUD_SECOND);
			}
			if (ret)
				return ret;
			st = SC_LD_WAIT_STX;
			break;

		case SC_LD_WAIT_STX:
			if (--retries == 0)
				break;
			st = SC_LD_RESET;
			for (i = 0; i < SC_STX_TRIES; i++) {
				c = sc_rx(sc, SC_RX_TIMEOUT_MS);
				if (c == -EINTR)
					return c;
				if (c != SC_STX)
					continue;
				ret = sc_send_header(sc, img, hdr);
				if (ret)
					return ret;
				idx = hdr;
				st = SC_LD_WAIT_ACK;
				break;
			}
			break;

		case SC_LD_WAIT_ACK:
			c = sc_rx(sc, SC_RX_TIMEOUT_MS);
			if (c == -EINTR) {
				return c;
			} else if (c == SC_ACK) {
				st = SC_LD_SEND;
			} else if (c == SC_STX) {
				if (stx_in_ack)
					retries--;
				stx_in_ack = true;
			} else if (c == SC_NAK) {
				/* error code: 4 bytes (first), 2 (second) */
				for (i = 0; i < (first ? 4 : 2); i++)
					c = sc_rx(sc, SC_RX_TIMEOUT_MS);
				dev_dbg(sc->dev, "header rejected\n");
				st = SC_LD_WAIT_STX;
			} else if (c < 0) {
				st = SC_LD_RESET;
			} else {
				retries--;
			}
			break;

		case SC_LD_SEND:
			if (idx >= len - 1) {
				c = sc_rx(sc, SC_RX_TIMEOUT_MS);
				if (c == -EINTR)
					return c;
				if (c == img[len - 1])
					return sc_tx(sc, SC_ACK);
				if (c == SC_NAK)
					sc_rx(sc, SC_RX_TIMEOUT_MS);
				else
					sc_tx(sc, SC_NAK);
				dev_dbg(sc->dev, "checksum mismatch\n");
				st = SC_LD_RESET;
				break;
			}
			ret = sc_tx(sc, img[idx++]);
			if (ret)
				return ret;
			if (!(idx & 0x1ff))
				cond_resched();
			/*
			 * The second stage reports errors while receiving.
			 * Not after the last payload byte: the reply is then
			 * the checksum, which the branch above reads.
			 */
			if (!first && idx < len - 1 && sc_rx_poll(sc) >= 0) {
				dev_dbg(sc->dev, "upload aborted at %zu\n",
					idx);
				st = SC_LD_RESET;
			}
			break;
		}
	}
	return -ETIMEDOUT;
}

static int sc_load_image(struct sc14441 *sc, unsigned int i, u8 **img,
			 size_t *len)
{
	const struct firmware *fw;
	unsigned int line;
	int ret;

	ret = firmware_request_nowarn(&fw, sc->fw_name[i], sc->dev);
	if (ret)
		return ret;
	ret = sc_ihex_to_image(fw->data, fw->size, i == 1, NULL, 0, len,
			       &line);
	if (!ret) {
		*img = kvmalloc(*len, GFP_KERNEL);
		if (!*img)
			ret = -ENOMEM;
		else
			ret = sc_ihex_to_image(fw->data, fw->size, i == 1,
					       *img, *len, len, &line);
	}
	release_firmware(fw);
	if (ret == -EINVAL || ret == -EFBIG)
		dev_err(sc->dev, "%s: invalid Intel HEX file (record %u)\n",
			sc->fw_name[i], line);
	return ret;
}

/* Patch the second stage; @cal_done tells if the calibration went in. */
static int sc_patch_image(struct sc14441 *sc, u8 *img, size_t len,
			  bool *cal_done)
{
	struct sc_cal cal;
	size_t cell_len = 0;
	u8 *cell = NULL;
	bool have_cal;
	int ret = -ENOENT;

	if (sc->cal_cell) {
		cell = nvmem_cell_read(sc->cal_cell, &cell_len);
		if (IS_ERR(cell)) {
			ret = PTR_ERR(cell);
			cell = NULL;
		} else {
			ret = sc_cal_parse(cell, cell_len, &cal);
		}
	}
	if (ret)
		dev_warn(sc->dev, "no valid calibration data (%d)\n", ret);
	have_cal = !ret;

	ret = sc_fw_patch(img, len, have_cal ? &cal : NULL, cal_done);
	if (ret)
		dev_err(sc->dev, "%s: no parameter area\n", sc->fw_name[1]);
	else if (have_cal && !*cal_done)
		dev_warn(sc->dev, "calibration data do not match firmware\n");
	kfree(cell);
	return ret;
}

static void sc14441_work(struct work_struct *work)
{
	struct sc14441 *sc = container_of(work, struct sc14441, work);
	u8 *img[2] = { NULL, NULL };
	size_t len[2];
	bool cal_done = false;
	int ret, i;

	for (i = 0; i < 2; i++) {
		ret = sc_load_image(sc, i, &img[i], &len[i]);
		if (ret == -ENOENT) {
			dev_warn(sc->dev,
				 "firmware %s not found, install it with avm-fon-fw-installer\n",
				 sc->fw_name[i]);
			atomic_set(&sc->state, -ENOENT);
			goto out_free;
		}
		if (ret)
			goto out_fail;
	}
	ret = sc_patch_image(sc, img[1], len[1], &cal_done);
	if (ret)
		goto out_fail;

	dev_info(sc->dev, "starting firmware upload\n");
	ret = sc_usif_enable(sc);
	if (ret) {
		dev_err(sc->dev, "USIF block does not come up\n");
		goto out_fail;
	}
	for (i = 0; i < SC_PAIR_TRIES; i++) {
		ret = sc_upload(sc, img[0], len[0], true);
		if (ret)
			break;
		ret = sc_upload(sc, img[1], len[1], false);
		if (!ret || ret == -EINTR)
			break;
	}
	if (!ret)
		ret = sc_sleep(sc, SC_SETTLE_MS);
	if (ret)
		goto out_fail;

	dev_info(sc->dev, "chip running%s\n",
		 cal_done ? "" : " without calibration, analog port disabled");
	atomic_set(&sc->state, cal_done ? 0 : -ENODATA);
	goto out_free;

out_fail:
	if (ret != -EINTR)
		dev_err(sc->dev, "firmware upload failed (%d)\n", ret);
	gpiod_set_value_cansleep(sc->reset, 1);
	sc_usif_disable(sc);
	atomic_set(&sc->state, -EIO);
out_free:
	kvfree(img[0]);
	kvfree(img[1]);
}

int avm_sc14441_state(struct device_node *np)
{
	struct sc14441 *sc;
	unsigned long flags;
	int ret = -EPROBE_DEFER;

	spin_lock_irqsave(&sc14441_lock, flags);
	list_for_each_entry(sc, &sc14441_list, node) {
		if (sc->dev->of_node == np) {
			ret = atomic_read(&sc->state);
			break;
		}
	}
	spin_unlock_irqrestore(&sc14441_lock, flags);
	return ret;
}

static int sc14441_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct sc14441 *sc;
	struct clk *clk;
	int ret, i;

	sc = devm_kzalloc(dev, sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->dev = dev;
	atomic_set(&sc->state, -EPROBE_DEFER);
	INIT_WORK(&sc->work, sc14441_work);

	for (i = 0; i < 2; i++) {
		ret = of_property_read_string_index(np, "firmware-name", i,
						    &sc->fw_name[i]);
		if (ret)
			return dev_err_probe(dev, ret, "firmware-name\n");
	}

	sc->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sc->base))
		return PTR_ERR(sc->base);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "USIF clock\n");
	/*
	 * The AHB gate is shared with PCIe and USB and the platform clock
	 * code keeps no reference count, so it is enabled but never
	 * disabled here.
	 */
	clk = devm_clk_get(dev, "ahb");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "AHB clock\n");
	ret = clk_prepare_enable(clk);
	if (ret)
		return dev_err_probe(dev, ret, "AHB clock\n");

	sc->pctl = devm_pinctrl_get(dev);
	if (IS_ERR(sc->pctl))
		return dev_err_probe(dev, PTR_ERR(sc->pctl), "pinctrl\n");
	sc->pins_default = pinctrl_lookup_state(sc->pctl,
						PINCTRL_STATE_DEFAULT);
	if (IS_ERR(sc->pins_default))
		return dev_err_probe(dev, PTR_ERR(sc->pins_default),
				     "pinctrl state default\n");
	sc->pins_idle = pinctrl_lookup_state(sc->pctl, PINCTRL_STATE_IDLE);
	if (IS_ERR(sc->pins_idle))
		return dev_err_probe(dev, PTR_ERR(sc->pins_idle),
				     "pinctrl state idle\n");

	/* hold the chip in reset until the upload starts */
	sc->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sc->reset))
		return dev_err_probe(dev, PTR_ERR(sc->reset), "reset gpio\n");
	/* requested only around a reset, it takes the pin from the UART */
	if (gpiod_count(dev, "avm,rx") != 1)
		return dev_err_probe(dev, -EINVAL, "avm,rx-gpios\n");

	sc->cal_cell = devm_nvmem_cell_get(dev, "calibration");
	if (IS_ERR(sc->cal_cell)) {
		ret = PTR_ERR(sc->cal_cell);
		if (ret == -EPROBE_DEFER)
			return ret;
		sc->cal_cell = NULL;
	}

	platform_set_drvdata(pdev, sc);
	spin_lock_irq(&sc14441_lock);
	list_add_tail(&sc->node, &sc14441_list);
	spin_unlock_irq(&sc14441_lock);
	queue_work(system_long_wq, &sc->work);
	return 0;
}

static void sc14441_remove(struct platform_device *pdev)
{
	struct sc14441 *sc = platform_get_drvdata(pdev);

	spin_lock_irq(&sc14441_lock);
	list_del(&sc->node);
	spin_unlock_irq(&sc14441_lock);

	WRITE_ONCE(sc->stop, true);
	cancel_work_sync(&sc->work);

	/* leave the chip in reset and the USIF block in config mode */
	gpiod_set_value_cansleep(sc->reset, 1);
	sc_usif_disable(sc);
}

static const struct of_device_id sc14441_of_match[] = {
	{ .compatible = "avm,fritz7360sl-sc14441" },
	{ }
};
MODULE_DEVICE_TABLE(of, sc14441_of_match);

struct platform_driver avm_sc14441_driver = {
	.probe = sc14441_probe,
	.remove = sc14441_remove,
	.driver = {
		.name = "avm-sc14441",
		.of_match_table = sc14441_of_match,
	},
};

MODULE_FIRMWARE("dectfw_firstlevel_441.hex");
MODULE_FIRMWARE("dectfw_secondlevel_441.hex");
