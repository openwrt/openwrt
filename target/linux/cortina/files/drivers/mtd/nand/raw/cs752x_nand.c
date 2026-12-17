// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/rawnand.h>
#include <linux/mtd/partitions.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/unaligned.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/of.h>

#define CS75XX_PIO_REQUEST_TIMEOUT_US	10000U
#define CS75XX_STATUS_POLL_US	20
#define CS75XX_NAND_RESET_TIMING	0x00041703

#define FLASH_STATUS		0x08
#define FLASH_TYPE		0x0c
#define FLASH_NF_ACCESS		0x28
#define FLASH_NF_COUNT		0x2c
#define FLASH_NF_COMMAND	0x30
#define FLASH_NF_ADDRESS_1	0x34
#define FLASH_NF_ADDRESS_2	0x38
#define FLASH_NF_DATA		0x3c
#define FLASH_NF_TIMING		0x40
#define FLASH_NF_ECC_STATUS	0x44
#define FLASH_NF_ECC_CONTROL	0x48
#define FLASH_NF_ECC_OOB	0x4c
#define FLASH_NF_ECC_GEN0	0x50
#define FLASH_FLASH_ACCESS_START 0xa4
#define FLASH_NF_ECC_RESET	0xa8
#define FLASH_FLASH_INTERRUPT	0xac
#define FLASH_NF_BCH_CONTROL	0xd0

#define FLASH_TYPE_MODE_MASK	GENMASK(14, 12)
#define FLASH_TYPE_WIDTH_16	BIT(11)
#define FLASH_TYPE_NAND_512	0x4000
#define FLASH_TYPE_NAND_2K	0x5000
#define FLASH_TYPE_NAND_4K	0x6000
#define FLASH_TYPE_NAND_4K_224	0x7000

#define NF_ACCESS_EXTADDR(x)	((x) & 0xff)
#define NF_ACCESS_WIDTH8	(0x0 << 10)
#define NF_ACCESS_WIDTH32	(0x2 << 10)
#define NF_ACCESS_CE_ALT	BIT(15)

#define NF_CNT_CMD(x)		((x) & 0x3)
#define NF_CNT_ADDR(x)		(((x) & 0x7) << 4)
#define NF_CNT_DATA(x)		(((x) & 0x3fff) << 8)
#define NF_CNT_OOB(x)		(((x) & 0x3ffU) << 22)
#define NCNT_EMPTY_OOB		0x3ff
#define NCNT_EMPTY_DATA		0x3fff
#define NCNT_EMPTY_ADDR		0x7
#define NCNT_EMPTY_CMD		0x3

#define FLASH_START_REGREQ	BIT(0)
#define FLASH_START_CMD(x)	(((x) & 0x3) << 12)
#define FLASH_RD		0x2
#define FLASH_WT		0x3

#define ECC_RESET_ECC_CLR	BIT(0)
#define ECC_RESET_FIFO_CLR	BIT(1)
#define ECC_RESET_NF_RESET	BIT(2)

#define FLASH_INT_REGIRQ	BIT(0)

#define ECC_CTL_CODESEL(x)	(((x) & 0xf) << 4)
#define ECC_CTL_EN		BIT(8)

#define ECC_STS_STATUS(v)	((v) & 0x3)
#define ECC_STS_ERRBIT(v)	(((v) >> 3) & 0xf)
#define ECC_STS_ERRBYTE(v)	(((v) >> 7) & 0x1ff)
#define ECC_STS_DONE		BIT(31)
#define ECC_NO_ERR		0x0
#define ECC_1BIT_DATA_ERR	0x1
#define ECC_1BIT_ECC_ERR	0x2
#define ECC_UNCORRECTABLE	0x3

#define FLASH_STATUS_NSTATE_MASK	(0x0f << 8)

struct cs752x_nand_host {
	struct nand_controller	controller;
	struct nand_chip	chip;
	struct device		*dev;
	struct device_node	*flash;
	struct kref		refs;
	/* Serialize hardware transfers against detach, inside controller.lock. */
	struct mutex		io_lock;

	void __iomem		*iobase_fl;
	u32			original_flash_type;
	u32			original_timing;
	u32			mode;
	u8			cs;
	int			bitflips;
	bool			use_hwecc;
	bool			scanned;
	bool			detached;

	u8			*ecc_calc;
	u8			*ecc_code;
};

/* The controller sequences complete transactions; do not split CMD/ADDR. */
struct cs752x_nand_op {
	u32 command;
	u64 address;
	unsigned int ncmds;
	unsigned int naddrs;
	const struct nand_op_instr *data;
	unsigned int waitrdy_timeout_ms;
	unsigned int waitrdy_delay_ns;
	unsigned int delay_ns;
	bool wait_ready;
};

static inline struct cs752x_nand_host *to_host(struct nand_chip *chip)
{
	return container_of(chip, struct cs752x_nand_host, chip);
}

static inline u32 fl_readl(struct cs752x_nand_host *h, u32 reg)
{
	return readl(h->iobase_fl + reg);
}

static inline void fl_writel(struct cs752x_nand_host *h, u32 reg, u32 val)
{
	writel(val, h->iobase_fl + reg);
}

static void cs752x_set_flash_type(struct cs752x_nand_host *h, u32 mode)
{
	u32 value = fl_readl(h, FLASH_TYPE);
	u32 mask = FLASH_TYPE_MODE_MASK | FLASH_TYPE_WIDTH_16;
	u32 next = (value & ~mask) | mode;

	if (value != next)
		fl_writel(h, FLASH_TYPE, next);
}

static void cs752x_restore_flash_config(void *data)
{
	struct cs752x_nand_host *h = data;

	fl_writel(h, FLASH_NF_TIMING, h->original_timing);
	cs752x_set_flash_type(h, h->original_flash_type);
}

static int check_flash_ctrl_status(struct cs752x_nand_host *h)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(h->iobase_fl + FLASH_STATUS, val,
				 !(val & FLASH_STATUS_NSTATE_MASK),
				 CS75XX_STATUS_POLL_US, 1000000);
	if (ret)
		dev_err(h->dev, "FLASH_STATUS busy: 0x%x\n", val);
	return ret;
}

static int wait_reg(struct cs752x_nand_host *h, u32 reg, u32 bit, const char *what)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(h->iobase_fl + reg, val, val & bit,
				 CS75XX_STATUS_POLL_US, 2000000);
	if (ret)
		dev_err(h->dev, "%s timeout\n", what);
	return ret;
}

static void reset_ecc_bch_registers(struct cs752x_nand_host *h)
{
	fl_writel(h, FLASH_NF_ECC_RESET, ECC_RESET_ECC_CLR | ECC_RESET_FIFO_CLR);
	fl_writel(h, FLASH_FLASH_INTERRUPT, FLASH_INT_REGIRQ);
	fl_writel(h, FLASH_NF_ECC_RESET, ECC_RESET_ECC_CLR);
	fl_writel(h, FLASH_NF_BCH_CONTROL, 0);
	fl_writel(h, FLASH_NF_ECC_CONTROL, 0);
}

static void cs752x_nand_reset_fsm(struct cs752x_nand_host *h)
{
	fl_writel(h, FLASH_NF_ECC_CONTROL, 0);
	fl_writel(h, FLASH_NF_ECC_RESET,
		  ECC_RESET_ECC_CLR | ECC_RESET_FIFO_CLR | ECC_RESET_NF_RESET);
}

static int cs752x_page_op_begin(struct cs752x_nand_host *h)
{
	int ret = check_flash_ctrl_status(h);

	if (ret) {
		cs752x_nand_reset_fsm(h);
		return ret;
	}
	reset_ecc_bch_registers(h);
	return 0;
}

static int cs752x_nand_request(struct cs752x_nand_host *h, bool write,
			       const u8 *data, const struct cs752x_nand_op *first)
{
	u32 value;

	/* No register request is in flight when we let another task run. */
	cond_resched();
	if (data)
		fl_writel(h, FLASH_NF_DATA, get_unaligned_le32(data));
	fl_writel(h, FLASH_FLASH_ACCESS_START,
		  FLASH_START_REGREQ | FLASH_START_CMD(write ? FLASH_WT : FLASH_RD));

	/*
	 * The first register request launches the entire read sequence.
	 * Bound it by WAITRDY and check R/B before consuming the first word.
	 * Further words have only the register handshake.
	 */
	if (first && !write && first->data && first->wait_ready) {
		const struct nand_interface_config *conf = nand_get_interface_config(&h->chip);
		int ret;

		ndelay(NAND_COMMON_TIMING_NS(conf, tWB_max));
		ret = readl_poll_timeout(h->iobase_fl + FLASH_FLASH_ACCESS_START, value,
					 !(value & FLASH_START_REGREQ) &&
					 (fl_readl(h, FLASH_STATUS) & BIT(26)),
					 CS75XX_STATUS_POLL_US,
					 (u64)first->waitrdy_timeout_ms * 1000);
		if (!ret && first->waitrdy_delay_ns)
			ndelay(first->waitrdy_delay_ns);
		return ret;
	}

	/* Most requests complete before the first few register reads. */
	for (int i = 0; i < 4; i++) {
		if (!(fl_readl(h, FLASH_FLASH_ACCESS_START) & FLASH_START_REGREQ))
			return 0;
		cpu_relax();
	}

	/* Time asleep after completion must not shorten the next request. */
	return readl_poll_timeout(h->iobase_fl + FLASH_FLASH_ACCESS_START, value,
				  !(value & FLASH_START_REGREQ), 10,
				  CS75XX_PIO_REQUEST_TIMEOUT_US);
}

static int cs752x_nand_words(struct cs752x_nand_host *h, u8 *buf,
			     unsigned int len, bool write,
			     const struct cs752x_nand_op *first)
{
	unsigned int i;
	int ret;

	if (len % sizeof(u32))
		return -EINVAL;
	for (i = 0; i < len; i += sizeof(u32)) {
		ret = cs752x_nand_request(h, write, write ? buf + i : NULL, i ? NULL : first);
		if (ret)
			return ret;
		if (!write)
			put_unaligned_le32(fl_readl(h, FLASH_NF_DATA), buf + i);
	}
	return 0;
}

static int fill_hamming_oob_data(struct cs752x_nand_host *h)
{
	struct nand_chip *chip = &h->chip;
	struct mtd_info *mtd = nand_to_mtd(chip);
	u8 *ecc_calc = h->ecc_calc;
	int eccsteps = chip->ecc.steps, eccbytes = chip->ecc.bytes;
	int i, j, ret;

	ret = wait_reg(h, FLASH_NF_ECC_STATUS, ECC_STS_DONE, "ecc gen");
	if (ret)
		return ret;
	fl_writel(h, FLASH_NF_ECC_CONTROL,
		  fl_readl(h, FLASH_NF_ECC_CONTROL) & ~ECC_CTL_EN);

	for (i = 0, j = 0; eccsteps; eccsteps--, i++, j += eccbytes) {
		u32 v = fl_readl(h, FLASH_NF_ECC_GEN0 + 4 * i);

		ecc_calc[j]     = v & 0xff;
		ecc_calc[j + 1] = (v >> 8) & 0xff;
		ecc_calc[j + 2] = (v >> 16) & 0xff;
	}
	return mtd_ooblayout_set_eccbytes(mtd, ecc_calc, chip->oob_poi, 0,
					  chip->ecc.total);
}

static int hamming_correct(struct cs752x_nand_host *h, u8 *buf, int page)
{
	struct nand_chip *chip = &h->chip;
	struct mtd_info *mtd = nand_to_mtd(chip);
	u8 *ecc_code = h->ecc_code;
	int eccsteps = chip->ecc.steps, eccbytes = chip->ecc.bytes;
	int eccsize = chip->ecc.size;
	int step, max_bitflips = 0, ret;
	u8 *p = buf;

	ret = wait_reg(h, FLASH_NF_ECC_STATUS, ECC_STS_DONE, "ecc gen");
	if (ret)
		return ret;
	fl_writel(h, FLASH_NF_ECC_CONTROL,
		  fl_readl(h, FLASH_NF_ECC_CONTROL) & ~ECC_CTL_EN);

	ret = mtd_ooblayout_get_eccbytes(mtd, ecc_code, chip->oob_poi, 0, chip->ecc.total);
	if (ret)
		return ret;

	for (step = 0; step < eccsteps; step++, p += eccsize) {
		int i = step * eccbytes;
		u32 sts, ctl;

		fl_writel(h, FLASH_NF_ECC_OOB,
			  ecc_code[i] | (ecc_code[i + 1] << 8) | (ecc_code[i + 2] << 16));
		ctl = fl_readl(h, FLASH_NF_ECC_CONTROL) & ~ECC_CTL_CODESEL(0xf);
		fl_writel(h, FLASH_NF_ECC_CONTROL, ctl | ECC_CTL_CODESEL(step));

		sts = fl_readl(h, FLASH_NF_ECC_STATUS);
		switch (ECC_STS_STATUS(sts)) {
		case ECC_NO_ERR:
			break;
		case ECC_1BIT_DATA_ERR:
			if (ECC_STS_ERRBYTE(sts) >= eccsize || ECC_STS_ERRBIT(sts) >= 8) {
				mtd->ecc_stats.failed++;
				break;
			}
			p[ECC_STS_ERRBYTE(sts)] ^= BIT(ECC_STS_ERRBIT(sts));
			mtd->ecc_stats.corrected++;
			max_bitflips = max(max_bitflips, 1);
			dev_dbg(h->dev, "page %d step %d: 1-bit data error corrected\n",
				page, step);
			break;
		case ECC_1BIT_ECC_ERR:
			mtd->ecc_stats.corrected++;
			max_bitflips = max(max_bitflips, 1);
			dev_dbg(h->dev, "page %d step %d: 1-bit ecc error\n", page, step);
			break;
		case ECC_UNCORRECTABLE:
			ret = nand_check_erased_ecc_chunk(p, eccsize, &ecc_code[i],
							  eccbytes, NULL, 0,
							  chip->ecc.strength);
			if (ret < 0) {
				mtd->ecc_stats.failed++;
				dev_dbg(h->dev, "page %d step %d: uncorrectable\n",
					page, step);
				break;
			}
			mtd->ecc_stats.corrected += ret;
			max_bitflips = max(max_bitflips, ret);
			break;
		}
	}
	return max_bitflips;
}

static int cs752x_nand_wait_ready(struct cs752x_nand_host *h,
				  unsigned int timeout_ms)
{
	const struct nand_interface_config *conf;
	u32 value;

	/* R/B can remain high for tWB after a command has been issued. */
	conf = nand_get_interface_config(&h->chip);
	ndelay(NAND_COMMON_TIMING_NS(conf, tWB_max));

	/* nflash_rbIn_d is the sampled NAND R/B input, not the FSM state. */
	return readl_poll_timeout(h->iobase_fl + FLASH_STATUS, value,
				 value & BIT(26), CS75XX_STATUS_POLL_US,
				 (u64)timeout_ms * 1000);
}

static int cs752x_nand_hwecc_op(struct cs752x_nand_host *h,
				const struct cs752x_nand_op *p)
{
	struct nand_chip *chip = &h->chip;
	struct mtd_info *mtd = nand_to_mtd(chip);
	bool write = p->data->type == NAND_OP_DATA_OUT_INSTR;
	u32 count, access;
	int ret;

	ret = cs752x_page_op_begin(h);
	if (ret)
		return ret;
	fl_writel(h, FLASH_NF_ECC_CONTROL, ECC_CTL_EN);
	count = NF_CNT_DATA(mtd->writesize - 1) | NF_CNT_OOB(mtd->oobsize - 1) |
		NF_CNT_ADDR(p->naddrs - 1) | NF_CNT_CMD(p->ncmds - 1);
	access = NF_ACCESS_WIDTH32 |
		 NF_ACCESS_EXTADDR(((p->address >> 16) << chip->page_shift) >> 27);
	if (h->cs)
		access |= NF_ACCESS_CE_ALT;
	fl_writel(h, FLASH_NF_COUNT, count);
	fl_writel(h, FLASH_NF_COMMAND, p->command);
	fl_writel(h, FLASH_NF_ADDRESS_1, lower_32_bits(p->address));
	fl_writel(h, FLASH_NF_ADDRESS_2, upper_32_bits(p->address));
	fl_writel(h, FLASH_NF_ACCESS, access);
	ret = cs752x_nand_words(h, write ? (u8 *)p->data->ctx.data.buf.out :
				       p->data->ctx.data.buf.in,
			       mtd->writesize, write, p);
	if (!ret && write)
		ret = fill_hamming_oob_data(h);
	if (!ret)
		ret = cs752x_nand_words(h, chip->oob_poi, mtd->oobsize, write, NULL);
	if (!ret && write && p->wait_ready)
		ret = cs752x_nand_wait_ready(h, p->waitrdy_timeout_ms);
	if (p->delay_ns)
		ndelay(p->delay_ns);
	if (!ret && !write) {
		/* Consume the live correction registers before dropping io_lock. */
		ret = hamming_correct(h, p->data->ctx.data.buf.in, p->address >> 16);
		if (ret >= 0) {
			h->bitflips = ret;
			return 0;
		}
	}
	if (ret)
		cs752x_nand_reset_fsm(h);
	return ret;
}

static int cs752x_nand_pio(struct cs752x_nand_host *h,
			   const struct cs752x_nand_op *p, u8 *buf,
			   unsigned int len, bool write)
{
	unsigned int i, step = 1;
	int ret;

	ret = cs752x_page_op_begin(h);
	if (ret)
		return ret;
	fl_writel(h, FLASH_NF_COUNT,
		  NF_CNT_OOB(NCNT_EMPTY_OOB) |
		  NF_CNT_DATA(len ? len - 1 : NCNT_EMPTY_DATA) |
		  NF_CNT_ADDR(p->naddrs ? p->naddrs - 1 : NCNT_EMPTY_ADDR) |
		  NF_CNT_CMD(p->ncmds ? p->ncmds - 1 : NCNT_EMPTY_CMD));
	fl_writel(h, FLASH_NF_COMMAND, p->command);
	fl_writel(h, FLASH_NF_ADDRESS_1, lower_32_bits(p->address));
	fl_writel(h, FLASH_NF_ADDRESS_2, upper_32_bits(p->address));
	/*
	 * Explicit row cycles are in ADDRESS_1/_2. Match the vendor erase
	 * and OOB register-PIO paths, which leave aperture EXTADDR zero.
	 */
	if (len && IS_ALIGNED(len, sizeof(u32)) && !p->data->ctx.data.force_8bit &&
	    (write || ((p->command & 0xff) == NAND_CMD_READ0 &&
		       len >= nand_to_mtd(&h->chip)->writesize && !(p->address & 3))))
		step = sizeof(u32);

	fl_writel(h, FLASH_NF_ACCESS,
		  (step == sizeof(u32) ? NF_ACCESS_WIDTH32 : NF_ACCESS_WIDTH8) |
		  (h->cs ? NF_ACCESS_CE_ALT : 0));

	if (step == sizeof(u32)) {
		ret = cs752x_nand_words(h, buf, len, write, p);
		if (ret)
			goto out;
		goto wait_ready;
	}

	for (i = 0; i < max(len, 1U); i++) {
		const u8 *data = write && len ? buf + i : NULL;
		u8 byte[sizeof(u32)];

		if (data) {
			/* Supply the same byte on every lane of the data register. */
			memset(byte, *data, sizeof(byte));
			data = byte;
		}

		ret = cs752x_nand_request(h, write, data, i ? NULL : p);
		if (ret)
			goto out;
		if (!write && len)
			buf[i] = fl_readl(h, FLASH_NF_DATA) >> ((i % 4) * 8);
	}
wait_ready:
	if (p->wait_ready && (write || !p->data))
		ret = cs752x_nand_wait_ready(h, p->waitrdy_timeout_ms);
	if (p->delay_ns)
		ndelay(p->delay_ns);
out:
	fl_writel(h, FLASH_NF_ECC_RESET,
		  ECC_RESET_ECC_CLR | ECC_RESET_FIFO_CLR | ECC_RESET_NF_RESET);
	return ret;
}

static bool cs752x_nand_full_page(const struct cs752x_nand_op *op, unsigned int len,
				  const struct mtd_info *mtd)
{
	/* A full page operation needs a data phase and both commands. */
	if (!op->data || op->ncmds != 2)
		return false;

	/* Two column bytes and at least two row bytes are required. */
	if (op->naddrs < 4)
		return false;

	/* The ECC engine starts at column zero and covers the entire page. */
	if (op->address & 0xffff)
		return false;

	return len == mtd->writesize;
}

static int cs752x_nand_exec_subop(struct nand_chip *chip,
				  const struct nand_subop *subop)
{
	struct cs752x_nand_host *h = to_host(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	struct cs752x_nand_op p = {};
	unsigned int len = 0, i;
	u8 *buf = NULL;
	bool write = false;
	int ret;

	for (i = 0; i < subop->ninstrs; i++) {
		const struct nand_op_instr *instr = &subop->instrs[i];
		unsigned int off, j;

		p.delay_ns = max(p.delay_ns, instr->delay_ns);
		switch (instr->type) {
		case NAND_OP_CMD_INSTR:
			p.command |= (u32)instr->ctx.cmd.opcode << (p.ncmds * 8);
			p.ncmds++;
			break;
		case NAND_OP_ADDR_INSTR:
			off = nand_subop_get_addr_start_off(subop, i);
			p.naddrs = nand_subop_get_num_addr_cyc(subop, i);
			for (j = 0; j < p.naddrs; j++)
				p.address |= (u64)instr->ctx.addr.addrs[off + j] << (j * 8);
			break;
		case NAND_OP_DATA_IN_INSTR:
		case NAND_OP_DATA_OUT_INSTR:
			p.data = instr;
			write = instr->type == NAND_OP_DATA_OUT_INSTR;
			off = nand_subop_get_data_start_off(subop, i);
			len = nand_subop_get_data_len(subop, i);
			buf = write ? (u8 *)instr->ctx.data.buf.out + off :
				      instr->ctx.data.buf.in + off;
			break;
		case NAND_OP_WAITRDY_INSTR:
			p.wait_ready = true;
			p.waitrdy_delay_ns = instr->delay_ns;
			p.waitrdy_timeout_ms = instr->ctx.waitrdy.timeout_ms;
			break;
		}
	}

	if (!p.ncmds && !p.data) {
		ret = cs752x_nand_wait_ready(h, p.waitrdy_timeout_ms);
		if (p.delay_ns)
			ndelay(p.delay_ns);
		return ret;
	}

	if (h->use_hwecc && cs752x_nand_full_page(&p, len, mtd))
		return cs752x_nand_hwecc_op(h, &p);

	/* The register engine starts a reset command in write mode. */
	if (!p.data && p.ncmds == 1 && p.command == NAND_CMD_RESET)
		write = true;
	return cs752x_nand_pio(h, &p, buf, len, write);
}

static const struct nand_op_parser_pattern cs752x_nand_patterns[] = {
	NAND_OP_PARSER_PATTERN(cs752x_nand_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(false),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(false, 5),
			       NAND_OP_PARSER_PAT_DATA_OUT_ELEM(false, NCNT_EMPTY_DATA),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(true)),
	NAND_OP_PARSER_PATTERN(cs752x_nand_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(false),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(true, 5),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(true),
			       NAND_OP_PARSER_PAT_DATA_IN_ELEM(false, NCNT_EMPTY_DATA)),
	NAND_OP_PARSER_PATTERN(cs752x_nand_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(false),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(true, 5),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(true)),
	NAND_OP_PARSER_PATTERN(cs752x_nand_exec_subop,
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(false)),
};

static const struct nand_op_parser cs752x_nand_op_parser = {
	.patterns = cs752x_nand_patterns,
	.npatterns = ARRAY_SIZE(cs752x_nand_patterns),
};

static int cs752x_nand_exec_op(struct nand_chip *chip,
			       const struct nand_operation *op, bool check_only)
{
	struct cs752x_nand_host *h = to_host(chip);
	unsigned int i;
	int ret;

	if (!op->ninstrs)
		return -EOPNOTSUPP;

	/* The core can check an operation before selecting a target. */
	if (op->cs && (!check_only || op->cs != UINT_MAX))
		return -EOPNOTSUPP;

	for (i = 0; i < op->ninstrs; i++) {
		const struct nand_op_instr *instr = &op->instrs[i];

		switch (instr->type) {
		case NAND_OP_ADDR_INSTR:
			if (!instr->ctx.addr.naddrs || instr->ctx.addr.naddrs > 5)
				return -EOPNOTSUPP;
			break;
		case NAND_OP_DATA_OUT_INSTR:
		case NAND_OP_DATA_IN_INSTR:
			if (!instr->ctx.data.len ||
			    instr->ctx.data.len > NCNT_EMPTY_DATA)
				return -EOPNOTSUPP;
			break;
		case NAND_OP_WAITRDY_INSTR:
			if (!instr->ctx.waitrdy.timeout_ms)
				return -EOPNOTSUPP;
			break;
		case NAND_OP_CMD_INSTR:
			/* The PIO path resets the FSM between command sequences. */
			if (instr->ctx.cmd.opcode == NAND_CMD_READCACHESEQ ||
			    instr->ctx.cmd.opcode == NAND_CMD_READCACHEEND)
				return -EOPNOTSUPP;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	ret = nand_op_parser_exec_op(chip, &cs752x_nand_op_parser, op, true);
	if (ret || check_only)
		return ret;

	/* Serialize register access with controller detach. */
	guard(mutex)(&h->io_lock);
	if (h->detached)
		return -ENODEV;

	return nand_op_parser_exec_op(chip, &cs752x_nand_op_parser, op, false);
}

static int cs752x_nand_read_page_hwecc(struct nand_chip *chip, u8 *buf,
				       int oob_required, int page)
{
	struct cs752x_nand_host *h = to_host(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret;

	h->bitflips = 0;
	h->use_hwecc = true;
	ret = nand_read_page_op(chip, page, 0, buf, mtd->writesize);
	h->use_hwecc = false;
	return ret ?: h->bitflips;
}

static int cs752x_nand_write_page_hwecc(struct nand_chip *chip, const u8 *buf,
					int oob_required, int page)
{
	struct cs752x_nand_host *h = to_host(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret;

	h->use_hwecc = true;
	ret = nand_prog_page_op(chip, page, 0, buf, mtd->writesize);
	h->use_hwecc = false;
	return ret;
}

static bool cs752x_nand_hamming_supported(const struct nand_chip *chip,
					  const struct mtd_info *mtd)
{
	const struct nand_ecc_ctrl *ecc = &chip->ecc;

	/* Only large pages have a supported hardware ECC layout. */
	if (mtd->writesize != SZ_2K && mtd->writesize != SZ_4K)
		return false;

	/* The OOB layout defines these two spare area sizes. */
	if (mtd->oobsize != 64 && mtd->oobsize != 128)
		return false;

	/* The parity bytes are stored separately from the page data. */
	if (ecc->placement != NAND_ECC_PLACEMENT_UNKNOWN &&
	    ecc->placement != NAND_ECC_PLACEMENT_OOB)
		return false;

	/* The controller also supports BCH, but this driver uses Hamming. */
	if (ecc->algo != NAND_ECC_ALGO_UNKNOWN && ecc->algo != NAND_ECC_ALGO_HAMMING)
		return false;

	/* An unspecified step size defaults to the existing flash format. */
	if (ecc->size && ecc->size != 256)
		return false;

	/* Hamming corrects one bit per step. */
	if (ecc->strength && ecc->strength != 1)
		return false;

	return true;
}

static int cs752x_nand_sw_ecc(struct nand_chip *chip)
{
	struct nand_ecc_ctrl *ecc = &chip->ecc;
	struct mtd_info *mtd = nand_to_mtd(chip);

	if (ecc->placement != NAND_ECC_PLACEMENT_UNKNOWN &&
	    ecc->placement != NAND_ECC_PLACEMENT_OOB)
		return -EOPNOTSUPP;

	if (ecc->algo == NAND_ECC_ALGO_UNKNOWN)
		ecc->algo = NAND_ECC_ALGO_HAMMING;

	switch (ecc->algo) {
	case NAND_ECC_ALGO_HAMMING:
		if (!IS_ENABLED(CONFIG_MTD_NAND_ECC_SW_HAMMING))
			return -EOPNOTSUPP;
		if (ecc->strength > 1 || (ecc->size && ecc->size != 256 && ecc->size != 512))
			return -EINVAL;
		/* Small-page OOB layouts have room for one or two steps. */
		if (mtd->oobsize < 64) {
			unsigned int steps = mtd->writesize / (ecc->size ?: 256);

			if (steps > (mtd->oobsize == 8 ? 1 : 2))
				return -EINVAL;
		}
		if (mtd->oobsize != 8 && mtd->oobsize != 16 &&
		    mtd->oobsize != 64 && mtd->oobsize != 128)
			return -EOPNOTSUPP;
		return 0;
	case NAND_ECC_ALGO_BCH:
		if (!IS_ENABLED(CONFIG_MTD_NAND_ECC_SW_BCH) || mtd->oobsize < 64)
			return -EOPNOTSUPP;
		if (ecc->size && mtd->writesize % ecc->size)
			return -EINVAL;
		if (chip->base.ecc.user_conf.flags & NAND_ECC_MAXIMIZE_STRENGTH) {
			if (mtd->writesize < SZ_1K)
				return -EINVAL;
			/* The core only maximizes BCH with its large-page layout. */
			if (mtd->ooblayout &&
			    mtd->ooblayout != nand_get_large_page_ooblayout())
				return -EOPNOTSUPP;
			mtd_set_ooblayout(mtd, nand_get_large_page_ooblayout());
			return 0;
		}
		/* The core supplies defaults only when both values are absent. */
		if (!ecc->size)
			return ecc->strength ? -EINVAL : 0;
		if (!ecc->strength)
			return -EINVAL;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int cs752x_nand_check_oob(struct nand_chip *chip)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	struct mtd_oob_region ecc;
	bool flash_bbt = (chip->bbt_options & NAND_BBT_USE_FLASH) &&
			 !(chip->bbt_options & NAND_BBT_NO_OOB) && !chip->bbt_td;
	int ret;

	/* The default flash BBT uses bytes 8..11 and version byte 12. */
	if (flash_bbt && mtd->oobsize <= 12)
		return -EINVAL;

	if (chip->ecc.engine_type != NAND_ECC_ENGINE_TYPE_SOFT || mtd->oobsize < 64)
		return 0;

	ret = mtd_ooblayout_ecc(mtd, 0, &ecc);
	if (ret)
		return ret;

	/* Leave the bad block marker intact. */
	if (ecc.offset < 2)
		return -EINVAL;

	if (flash_bbt && ecc.offset <= 12)
		return -EINVAL;

	return 0;
}

static int cs752x_nand_attach_chip(struct nand_chip *chip)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	struct cs752x_nand_host *h = to_host(chip);
	int ecc_total, ret;
	u32 mode;

	if (chip->options & (NAND_BUSWIDTH_16 | NAND_NEED_SCRAMBLING))
		return -EOPNOTSUPP;

	/* Two column cycles leave at most three row cycles. */
	if (mtd->size > ((u64)mtd->writesize << 24))
		return -EOPNOTSUPP;

	/* The transfer count must include spare data. */
	if (mtd->writesize + mtd->oobsize > NCNT_EMPTY_DATA)
		return -EOPNOTSUPP;

	/* Full page transfers use the 32-bit data port. */
	if (!IS_ALIGNED(mtd->writesize, sizeof(u32)))
		return -EOPNOTSUPP;
	if (!IS_ALIGNED(mtd->oobsize, sizeof(u32)))
		return -EOPNOTSUPP;

	switch (mtd->writesize) {
	case SZ_512:
		mode = FLASH_TYPE_NAND_512;
		break;
	case SZ_2K:
		mode = FLASH_TYPE_NAND_2K;
		break;
	case SZ_4K:
		/* CS7542 uses a distinct encoding for 224-byte spare areas. */
		mode = mtd->oobsize == 224 ? FLASH_TYPE_NAND_4K_224 : FLASH_TYPE_NAND_4K;
		break;
	default:
		return -EOPNOTSUPP;
	}
	h->mode = mode;
	cs752x_set_flash_type(h, mode);

	chip->ecc.read_page_raw = nand_monolithic_read_page_raw;
	chip->ecc.write_page_raw = nand_monolithic_write_page_raw;

	switch (chip->ecc.engine_type) {
	case NAND_ECC_ENGINE_TYPE_NONE:
		chip->ecc.read_page = nand_monolithic_read_page_raw;
		chip->ecc.write_page = nand_monolithic_write_page_raw;
		fallthrough;
	case NAND_ECC_ENGINE_TYPE_SOFT:
		if (chip->ecc.engine_type == NAND_ECC_ENGINE_TYPE_SOFT) {
			ret = cs752x_nand_sw_ecc(chip);
			if (ret)
				return ret;
		}
		ret = check_flash_ctrl_status(h);
		if (ret)
			return ret;
		reset_ecc_bch_registers(h);
		return 0;
	case NAND_ECC_ENGINE_TYPE_ON_HOST:
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (!cs752x_nand_hamming_supported(chip, mtd))
		return -EINVAL;

	ecc_total = mtd->writesize / 256 * 3;
	/* The standard Hamming layout reserves the last 24 or 48 OOB bytes. */
	if (ecc_total > (mtd->oobsize == 64 ? 24 : 48))
		return -EINVAL;
	/*
	 * The page callbacks generate and write ECC for every step. Partial
	 * programming needs to leave the ECC of untouched steps erased so a
	 * later write can program their data and ECC together.
	 */
	chip->options |= NAND_NO_SUBPAGE_WRITE;
	chip->ecc.placement = NAND_ECC_PLACEMENT_OOB;
	chip->ecc.algo = NAND_ECC_ALGO_HAMMING;
	chip->ecc.size = 256;
	chip->ecc.bytes = 3;
	chip->ecc.strength = 1;

	h->ecc_calc = kzalloc(mtd->oobsize, GFP_KERNEL);
	h->ecc_code = kzalloc(mtd->oobsize, GFP_KERNEL);
	if (!h->ecc_calc || !h->ecc_code)
		return -ENOMEM;

	mtd_set_ooblayout(mtd, nand_get_large_page_hamming_ooblayout());

	chip->ecc.read_page	 = cs752x_nand_read_page_hwecc;
	chip->ecc.write_page	 = cs752x_nand_write_page_hwecc;

	return 0;
}

static const struct nand_controller_ops cs752x_nand_controller_ops = {
	.attach_chip = cs752x_nand_attach_chip,
	.exec_op = cs752x_nand_exec_op,
};

static void cs752x_nand_release(struct kref *refs)
{
	struct cs752x_nand_host *h = container_of(refs, typeof(*h), refs);

	if (h->scanned)
		nand_cleanup(&h->chip);
	kfree(h->ecc_code);
	kfree(h->ecc_calc);
	of_node_put(h->flash);
	put_device(h->dev);
	kfree(h);
}

static void cs752x_nand_put_host(void *data)
{
	struct cs752x_nand_host *h = data;

	kref_put(&h->refs, cs752x_nand_release);
}

static int cs752x_nand_mtd_get(struct mtd_info *mtd)
{
	struct cs752x_nand_host *h = to_host(mtd_to_nand(mtd));

	if (READ_ONCE(h->detached))
		return -ENODEV;
	kref_get(&h->refs);
	return 0;
}

static void cs752x_nand_mtd_put(struct mtd_info *mtd)
{
	cs752x_nand_put_host(to_host(mtd_to_nand(mtd)));
}

static void cs752x_nand_detach(struct cs752x_nand_host *h)
{
	/* Drain page operations (including ECC), then individual transfers. */
	guard(mutex)(&h->controller.lock);
	guard(mutex)(&h->io_lock);

	WRITE_ONCE(h->detached, true);
	/* Discard a cached page so detached readers cannot hit in the cache. */
	nand_get_data_buf(&h->chip);
}

static int cs752x_nand_check_wiring(struct device_node *controller,
				    struct device_node *flash)
{
	u32 rb;

	/* Reject requests for the irreversible randomizer before nand_scan(). */
	if (of_property_present(flash, "mxic,enable-randomizer-otp") ||
	    of_property_present(flash, "nand-randomizer") ||
	    of_property_present(flash, "rb-gpios") ||
	    of_property_present(flash, "wp-gpios"))
		return -EOPNOTSUPP;

	/* The status register samples a single native R/B input. */
	if (of_property_count_u32_elems(flash, "nand-rb") != 1 ||
	    of_property_read_u32(flash, "nand-rb", &rb) || rb)
		return -EINVAL;

	if (of_property_present(flash, "nand-ecc-engine")) {
		struct device_node *engine __free(device_node) =
			of_parse_phandle(flash, "nand-ecc-engine", 0);

		if (engine != controller)
			return -EOPNOTSUPP;
	}

	return 0;
}

static int cs752x_nand_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cs752x_nand_host *h;
	struct nand_chip *chip;
	struct mtd_info *mtd;
	struct reset_control *reset;
	struct clk *clk;
	u32 cs, mode;
	int err;
	struct device_node *flash __free(device_node) = NULL;

	if (of_property_present(dev->of_node, "cs-gpios"))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "GPIO chip selects are not supported\n");

	if (of_get_available_child_count(dev->of_node) != 1)
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "one connected NAND target is supported\n");
	flash = of_get_next_available_child(dev->of_node, NULL);
	if (!flash || !of_node_name_eq(flash, "nand"))
		return dev_err_probe(dev, -ENODEV, "missing NAND chip node\n");
	err = cs752x_nand_check_wiring(dev->of_node, flash);
	if (err)
		return dev_err_probe(dev, err, "unsupported NAND wiring or ECC engine\n");

	if (of_property_count_u32_elems(flash, "reg") != 1)
		return dev_err_probe(dev, -EINVAL, "expected one NAND chip select\n");

	err = of_property_read_u32(flash, "reg", &cs);
	if (err || cs > 1)
		return dev_err_probe(dev, -EINVAL, "invalid chip select\n");

	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	kref_init(&h->refs);
	mutex_init(&h->io_lock);
	h->dev = get_device(dev);
	h->flash = of_node_get(flash);
	/* Unwind this reference after all resources used at remove time. */
	err = devm_add_action_or_reset(dev, cs752x_nand_put_host, h);
	if (err)
		return err;

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "AXI clock\n");

	err = devm_clk_rate_exclusive_get(dev, clk);
	if (err)
		return dev_err_probe(dev, err, "hold the NAND clock rate\n");

	reset = devm_reset_control_get_optional_shared_deasserted(dev, NULL);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "flash reset\n");

	h->iobase_fl = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(h->iobase_fl))
		return PTR_ERR(h->iobase_fl);

	cs752x_nand_reset_fsm(h);
	err = check_flash_ctrl_status(h);
	if (err)
		return err;

	h->original_timing = fl_readl(h, FLASH_NF_TIMING);
	h->original_flash_type = fl_readl(h, FLASH_TYPE) &
				 (FLASH_TYPE_MODE_MASK | FLASH_TYPE_WIDTH_16);
	err = devm_add_action_or_reset(dev, cs752x_restore_flash_config, h);
	if (err)
		return err;

	/* RESET and READID use explicit counts before geometry is known. */
	mode = h->original_flash_type & FLASH_TYPE_MODE_MASK;
	if (mode < FLASH_TYPE_NAND_512)
		mode = FLASH_TYPE_NAND_2K;
	cs752x_set_flash_type(h, mode);

	/*
	 * Keep the reset timings (setup 4, hold 23, idle 3). The register
	 * engine issues command, address and data in one sequence. Delays
	 * on the pins depend on hardware. Check readiness before consuming
	 * read data and pad the end of the sequence.
	 */
	fl_writel(h, FLASH_NF_TIMING, CS75XX_NAND_RESET_TIMING);

	nand_controller_init(&h->controller);
	h->controller.ops = &cs752x_nand_controller_ops;

	chip = &h->chip;
	mtd = nand_to_mtd(chip);
	chip->controller = &h->controller;
	h->cs = cs;
	nand_set_flash_node(chip, h->flash);
	nand_set_controller_data(chip, h);
	mtd->dev.parent = dev;

	/* A flash-based BBT can be written during its initial scan. */
	chip->options |= NAND_SKIP_BBTSCAN;
	err = nand_scan(chip, 1);
	if (err)
		return dev_err_probe(dev, err, "NAND scan failed\n");

	h->scanned = true;
	if (chip->options & NAND_NEED_SCRAMBLING)
		return dev_err_probe(dev, -EOPNOTSUPP, "randomizer required\n");

	if (chip->bbt_options & NAND_BBT_USE_FLASH) {
		const struct nand_ecc_props *req = nanddev_get_ecc_requirements(&chip->base);

		if (!req->strength || !req->step_size ||
		    chip->ecc.engine_type == NAND_ECC_ENGINE_TYPE_NONE)
			return dev_err_probe(dev, -EINVAL, "cannot verify flash BBT ECC\n");
	}

	if (chip->ecc.engine_type != NAND_ECC_ENGINE_TYPE_NONE &&
	    !nand_ecc_is_strong_enough(&chip->base))
		return dev_err_probe(dev, -EINVAL, "insufficient NAND ECC strength\n");

	err = cs752x_nand_check_oob(chip);
	if (err)
		return dev_err_probe(dev, err, "invalid NAND ECC layout\n");

	err = nand_create_bbt(chip);
	if (err)
		return dev_err_probe(dev, err, "BBT scan failed\n");

	mtd->_get_device = cs752x_nand_mtd_get;
	mtd->_put_device = cs752x_nand_mtd_put;
	/* Register polling can sleep. Do not expose a panic-write path. */
	mtd->_panic_write = NULL;

	err = mtd_device_register(mtd, NULL, 0);
	if (err) {
		cs752x_nand_detach(h);
		return err;
	}

	platform_set_drvdata(pdev, h);
	return 0;
}

static void cs752x_nand_remove(struct platform_device *pdev)
{
	struct cs752x_nand_host *h = platform_get_drvdata(pdev);
	int err;

	/* Let MTD users flush pending writes while the hardware is live. */
	err = mtd_device_unregister(nand_to_mtd(&h->chip));
	cs752x_nand_detach(h);
	if (err)
		dev_err(h->dev, "cannot unregister detached NAND: %d\n", err);
}

static int cs752x_nand_restore(struct device *dev)
{
	struct cs752x_nand_host *h = dev_get_drvdata(dev);

	guard(mutex)(&h->controller.lock);
	guard(mutex)(&h->io_lock);
	cs752x_set_flash_type(h, h->mode);
	fl_writel(h, FLASH_NF_TIMING, CS75XX_NAND_RESET_TIMING);
	return cs752x_page_op_begin(h);
}

static const struct dev_pm_ops cs752x_nand_pm_ops = {
	.resume = cs752x_nand_restore,
	.restore = cs752x_nand_restore,
};

static const struct of_device_id cs752x_nand_dt_ids[] = {
	{ .compatible = "cortina,cs7542-nand" },
	{}
};
MODULE_DEVICE_TABLE(of, cs752x_nand_dt_ids);

static struct platform_driver cs752x_nand_driver = {
	.driver = {
		.name	= "cs752x_nand",
		.of_match_table = cs752x_nand_dt_ids,
		.pm	= pm_ptr(&cs752x_nand_pm_ops),
		/* Keep the board's boot flash out of manual bind/unbind. */
		.suppress_bind_attrs = true,
	},
	.probe		= cs752x_nand_probe,
	.remove		= cs752x_nand_remove,
};
module_platform_driver(cs752x_nand_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Fil Dunsky <filipp.dunsky@gmail.com>");
MODULE_DESCRIPTION("NAND flash driver for Cortina CS7542");
MODULE_ALIAS("platform:cs752x_nand");
