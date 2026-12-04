// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/module.h>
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
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/of.h>

#define CS75XX_PIO_TIMEOUT_MS	100
#define CS75XX_PIO_WORD_TIMEOUT_US	10000
#define CS75XX_STATUS_POLL_US	20
#define CS75XX_NAND_RESET_TIMING	0x00041703

#define FLASH_STATUS		0x08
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

	void __iomem		*iobase_fl;
	u8			cs;
	bool			use_hwecc;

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

static int cs752x_nand_words(struct cs752x_nand_host *h, u8 *buf,
			     unsigned int len, bool write, u64 deadline)
{
	u32 value;
	unsigned int i;
	int ret;

	if (len % sizeof(u32))
		return -EINVAL;
	for (i = 0; i < len; i += sizeof(u32)) {
		u64 now = ktime_get_ns();
		u64 timeout;

		if (now >= deadline)
			return -ETIMEDOUT;
		if (write)
			fl_writel(h, FLASH_NF_DATA, get_unaligned_le32(buf + i));
		fl_writel(h, FLASH_FLASH_ACCESS_START,
			  FLASH_START_REGREQ | FLASH_START_CMD(write ? FLASH_WT : FLASH_RD));
		timeout = min_t(u64, DIV_ROUND_UP_ULL(deadline - now, NSEC_PER_USEC),
				CS75XX_PIO_WORD_TIMEOUT_US);
		ret = readl_poll_timeout(h->iobase_fl + FLASH_FLASH_ACCESS_START,
					 value, !(value & FLASH_START_REGREQ),
					 0, timeout);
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
	int i, max_bitflips = 0, ret;
	u8 *p = buf;

	ret = wait_reg(h, FLASH_NF_ECC_STATUS, ECC_STS_DONE, "ecc gen");
	if (ret)
		return ret;
	fl_writel(h, FLASH_NF_ECC_CONTROL,
		  fl_readl(h, FLASH_NF_ECC_CONTROL) & ~ECC_CTL_EN);

	ret = mtd_ooblayout_get_eccbytes(mtd, ecc_code, chip->oob_poi, 0, chip->ecc.total);
	if (ret)
		return ret;

	for (i = 0; eccsteps; eccsteps--, i += eccbytes, p += eccsize) {
		u32 sts, ctl;
		int step = i / eccbytes;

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
			mtd->ecc_stats.failed++;
			dev_dbg(h->dev, "page %d step %d: uncorrectable\n", page, step);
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
	u64 deadline;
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
	/* Data and OOB share one transfer budget. */
	deadline = ktime_get_ns() + CS75XX_PIO_TIMEOUT_MS * (u64)NSEC_PER_MSEC;
	ret = cs752x_nand_words(h, write ? (u8 *)p->data->ctx.data.buf.out :
				       p->data->ctx.data.buf.in,
			       mtd->writesize, write, deadline);
	if (!ret && write) {
		u64 ecc_start = ktime_get_ns();

		ret = fill_hamming_oob_data(h);
		/* ECC completion has its own timeout. */
		deadline += ktime_get_ns() - ecc_start;
	}
	if (!ret)
		ret = cs752x_nand_words(h, chip->oob_poi, mtd->oobsize, write, deadline);
	if (!ret && p->wait_ready)
		ret = cs752x_nand_wait_ready(h, p->waitrdy_timeout_ms);
	if (p->delay_ns)
		ndelay(p->delay_ns);
	if (ret)
		cs752x_nand_reset_fsm(h);
	/* Read ECC registers remain live until the caller corrects the data. */
	return ret;
}

static int cs752x_nand_pio(struct cs752x_nand_host *h,
			   const struct cs752x_nand_op *p, u8 *buf,
			   unsigned int len, bool write)
{
	u64 deadline;
	u32 value;
	unsigned int i, step = write && len ? sizeof(u32) : 1;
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
	fl_writel(h, FLASH_NF_ACCESS,
		  (write && len ? NF_ACCESS_WIDTH32 : NF_ACCESS_WIDTH8) |
		  (h->cs ? NF_ACCESS_CE_ALT : 0));

	/* The PIO transfer has one budget, independent of the NAND R/B wait. */
	deadline = ktime_get_ns() + CS75XX_PIO_TIMEOUT_MS * (u64)NSEC_PER_MSEC;
	for (i = 0; i < max(len, 1U); i += step) {
		u64 now = ktime_get_ns();

		if (now >= deadline) {
			ret = -ETIMEDOUT;
			goto out;
		}
		if (write && len)
			fl_writel(h, FLASH_NF_DATA, get_unaligned_le32(buf + i));
		fl_writel(h, FLASH_FLASH_ACCESS_START,
			  FLASH_START_REGREQ | FLASH_START_CMD(write ? FLASH_WT : FLASH_RD));
		/* Poll without sleeping and measure the remaining wall-clock time. */
		ret = readl_poll_timeout(h->iobase_fl + FLASH_FLASH_ACCESS_START,
					 value, !(value & FLASH_START_REGREQ), 0,
					 DIV_ROUND_UP_ULL(deadline - now, NSEC_PER_USEC));
		if (ret)
			goto out;
		if (!write && len)
			buf[i] = fl_readl(h, FLASH_NF_DATA) >> ((i % 4) * 8);
	}
	ret = p->wait_ready ? cs752x_nand_wait_ready(h, p->waitrdy_timeout_ms) : 0;
	if (p->delay_ns)
		ndelay(p->delay_ns);
out:
	fl_writel(h, FLASH_NF_ECC_RESET,
		  ECC_RESET_ECC_CLR | ECC_RESET_FIFO_CLR | ECC_RESET_NF_RESET);
	return ret;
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

	if (h->use_hwecc && p.data && p.ncmds == 2 && p.naddrs >= 4 &&
	    !(p.address & 0xffff) && len == mtd->writesize)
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
			       NAND_OP_PARSER_PAT_DATA_IN_ELEM(false, NCNT_EMPTY_DATA)),
	NAND_OP_PARSER_PATTERN(cs752x_nand_exec_subop,
			       NAND_OP_PARSER_PAT_DATA_OUT_ELEM(false, NCNT_EMPTY_DATA)),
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
	unsigned int i;
	int ret;

	if (!op->ninstrs || (op->cs && !(check_only && op->cs == UINT_MAX)))
		return -EOPNOTSUPP;

	for (i = 0; i < op->ninstrs; i++) {
		const struct nand_op_instr *instr = &op->instrs[i];

		switch (instr->type) {
		case NAND_OP_ADDR_INSTR:
			if (!instr->ctx.addr.naddrs || instr->ctx.addr.naddrs > 5)
				return -EOPNOTSUPP;
			break;
		case NAND_OP_DATA_OUT_INSTR:
			if (instr->ctx.data.len % sizeof(u32))
				return -EOPNOTSUPP;
			fallthrough;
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

	return nand_op_parser_exec_op(chip, &cs752x_nand_op_parser, op, false);
}

static int cs752x_nand_read_page_hwecc(struct nand_chip *chip, u8 *buf,
				       int oob_required, int page)
{
	struct cs752x_nand_host *h = to_host(chip);
	struct mtd_info *mtd = nand_to_mtd(chip);
	int ret;

	h->use_hwecc = true;
	ret = nand_read_page_op(chip, page, 0, buf, mtd->writesize);
	h->use_hwecc = false;
	if (ret)
		return ret;
	ret = hamming_correct(h, buf, page);
	if (ret == -ETIMEDOUT)
		cs752x_nand_reset_fsm(h);
	return ret;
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

static int cs752x_nand_attach_chip(struct nand_chip *chip)
{
	struct mtd_info *mtd = nand_to_mtd(chip);
	struct cs752x_nand_host *h = to_host(chip);
	int ecc_total, ret;

	/* The data port transfers four bytes per register write on an x8 bus. */
	if (chip->options & NAND_BUSWIDTH_16 ||
	    mtd->writesize + mtd->oobsize > NCNT_EMPTY_DATA ||
	    mtd->writesize % sizeof(u32) || mtd->oobsize % sizeof(u32))
		return -EOPNOTSUPP;

	chip->ecc.read_page_raw = nand_monolithic_read_page_raw;
	chip->ecc.write_page_raw = nand_monolithic_write_page_raw;

	switch (chip->ecc.engine_type) {
	case NAND_ECC_ENGINE_TYPE_NONE:
	case NAND_ECC_ENGINE_TYPE_SOFT:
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

	/*
	 * The hardware also has Hamming-512 and BCH engines. This driver
	 * implements the Hamming-256 format used by the existing flash.
	 */
	if ((mtd->writesize != SZ_2K && mtd->writesize != SZ_4K) ||
	    (mtd->oobsize != 64 && mtd->oobsize != 128) ||
	    (chip->ecc.placement != NAND_ECC_PLACEMENT_UNKNOWN &&
	     chip->ecc.placement != NAND_ECC_PLACEMENT_OOB) ||
	    (chip->ecc.algo != NAND_ECC_ALGO_UNKNOWN &&
	     chip->ecc.algo != NAND_ECC_ALGO_HAMMING) ||
	    (chip->ecc.size && chip->ecc.size != 256) ||
	    (chip->ecc.strength && chip->ecc.strength != 1))
		return -EINVAL;

	ecc_total = mtd->writesize / 256 * 3;
	/* The standard Hamming layout reserves the last 24 or 48 OOB bytes. */
	if (ecc_total > (mtd->oobsize == 64 ? 24 : 48))
		return -EINVAL;
	chip->options |= NAND_NO_SUBPAGE_WRITE;
	chip->ecc.placement = NAND_ECC_PLACEMENT_OOB;
	chip->ecc.algo = NAND_ECC_ALGO_HAMMING;
	chip->ecc.size = 256;
	chip->ecc.bytes = 3;
	chip->ecc.strength = 1;

	h->ecc_calc = devm_kzalloc(h->dev, mtd->oobsize, GFP_KERNEL);
	h->ecc_code = devm_kzalloc(h->dev, mtd->oobsize, GFP_KERNEL);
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

static int cs752x_nand_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cs752x_nand_host *h;
	struct nand_chip *chip;
	struct mtd_info *mtd;
	struct reset_control *reset;
	struct clk *clk;
	u32 cs;
	int err;
	struct device_node *flash __free(device_node) = NULL;

	if (of_get_available_child_count(dev->of_node) != 1)
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "one connected NAND target is supported\n");
	flash = of_get_next_available_child(dev->of_node, NULL);
	if (!flash || !of_node_name_eq(flash, "nand"))
		return dev_err_probe(dev, -ENODEV, "missing NAND chip node\n");
	err = of_property_read_u32(flash, "reg", &cs);
	if (err || cs > 1)
		return dev_err_probe(dev, -EINVAL, "invalid chip select\n");

	h = devm_kzalloc(dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dev = dev;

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

	/* Use the controller's default asynchronous bus timing. */
	fl_writel(h, FLASH_NF_TIMING, CS75XX_NAND_RESET_TIMING);

	nand_controller_init(&h->controller);
	h->controller.ops = &cs752x_nand_controller_ops;

	chip = &h->chip;
	mtd = nand_to_mtd(chip);
	chip->controller = &h->controller;
	h->cs = cs;
	nand_set_flash_node(chip, flash);
	nand_set_controller_data(chip, h);
	mtd->dev.parent = dev;

	err = nand_scan(chip, 1);
	if (err)
		return dev_err_probe(dev, err, "NAND scan failed\n");

	/* Register polling can sleep. Do not expose a panic-write path. */
	mtd->_panic_write = NULL;

	err = mtd_device_register(mtd, NULL, 0);
	if (err) {
		nand_cleanup(chip);
		return err;
	}

	platform_set_drvdata(pdev, h);
	return 0;
}

static void cs752x_nand_remove(struct platform_device *pdev)
{
	struct cs752x_nand_host *h = platform_get_drvdata(pdev);
	struct nand_chip *chip = &h->chip;

	WARN_ON(mtd_device_unregister(nand_to_mtd(chip)));
	nand_cleanup(chip);
}

static const struct of_device_id cs752x_nand_dt_ids[] = {
	{ .compatible = "cortina,cs7542-nand" },
	{}
};
MODULE_DEVICE_TABLE(of, cs752x_nand_dt_ids);

static struct platform_driver cs752x_nand_driver = {
	.driver = {
		.name	= "cs752x_nand",
		.of_match_table = cs752x_nand_dt_ids,
		/* Fixed flash has no safe manual detach with active MTD users. */
		.suppress_bind_attrs = true,
	},
	.probe		= cs752x_nand_probe,
	.remove		= cs752x_nand_remove,
};
module_platform_driver(cs752x_nand_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NAND flash driver for Cortina CS7542");
MODULE_ALIAS("platform:cs752x_nand");
