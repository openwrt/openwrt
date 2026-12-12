// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS debugfs interface (root only, for diagnostics):
 *
 *   dpns/mib    accumulated NPU counters, one "name value" per line
 *   dpns/regs   write "ADDR" or "ADDR VALUE"; read returns "ADDR: VALUE"
 *   dpns/table  write "r ID INDEX [WORDS]" or "w ID INDEX W0 [W1 ...]";
 *               read returns the words of the last access
 *   dpns/flows  offloaded flows (one line per direction)
 *
 * Numbers accept a 0x prefix. Register addresses are offsets in the DPNS
 * block.
 */
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "dpns.h"
#include "sf_dpns_table.h"

#define DPNS_REG_SPACE		0x1000000
#define DPNS_DBG_ARGS_MAX	(3 + DPNS_TABLE_WORDS_MAX)

static int dpns_mib_show(struct seq_file *s, void *unused)
{
	struct dpns_priv *priv = s->private;
	const char *name;
	unsigned int i;

	mutex_lock(&priv->mib_lock);
	dpns_mib_update(priv);
	for (i = 0; i < NPU_MIB_NUM; i++) {
		name = dpns_mib_name(i);
		if (name)
			seq_printf(s, "%s %llu\n", name, priv->mib[i]);
	}
	for (i = 0; i < DPNS_PORTS; i++)
		seq_printf(s, "pkt_rcv_port%u %llu\npkt_rcv_port%u_bytes %llu\n",
			   i, priv->port_mib[i].packets,
			   i, priv->port_mib[i].bytes);
	mutex_unlock(&priv->mib_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dpns_mib);

/* split a user command into at most @max numbers after an optional verb */
static int dpns_dbg_parse(const char __user *ubuf, size_t len, char *buf,
			  size_t size, char **argv, int max)
{
	char *p;
	int argc = 0;

	if (!len || len >= size)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';

	p = strim(buf);
	while (p && *p) {
		if (argc == max)
			return -E2BIG;
		argv[argc++] = strsep(&p, " \t");
		p = p ? skip_spaces(p) : NULL;
	}

	return argc;
}

static int dpns_regs_show(struct seq_file *s, void *unused)
{
	struct dpns_priv *priv = s->private;

	mutex_lock(&priv->dbg_lock);
	seq_printf(s, "0x%06x: 0x%08x\n", priv->dbg_reg,
		   dpns_r32(priv, priv->dbg_reg));
	mutex_unlock(&priv->dbg_lock);

	return 0;
}

static ssize_t dpns_regs_write(struct file *file, const char __user *ubuf,
			       size_t len, loff_t *off)
{
	struct dpns_priv *priv = file_inode(file)->i_private;
	char buf[64], *argv[2];
	u32 reg, val;
	int argc;

	argc = dpns_dbg_parse(ubuf, len, buf, sizeof(buf), argv, ARRAY_SIZE(argv));
	if (argc < 1)
		return argc ? argc : -EINVAL;
	if (kstrtou32(argv[0], 0, &reg) || reg >= DPNS_REG_SPACE || reg % 4)
		return -EINVAL;
	if (argc == 2 && kstrtou32(argv[1], 0, &val))
		return -EINVAL;

	mutex_lock(&priv->dbg_lock);
	priv->dbg_reg = reg;
	if (argc == 2)
		dpns_w32(priv, reg, val);
	mutex_unlock(&priv->dbg_lock);

	return len;
}

static int dpns_regs_open(struct inode *inode, struct file *file)
{
	return single_open(file, dpns_regs_show, inode->i_private);
}

static const struct file_operations dpns_regs_fops = {
	.owner		= THIS_MODULE,
	.open		= dpns_regs_open,
	.read		= seq_read,
	.write		= dpns_regs_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int dpns_table_show(struct seq_file *s, void *unused)
{
	struct dpns_priv *priv = s->private;
	unsigned int i;

	mutex_lock(&priv->dbg_lock);
	seq_printf(s, "id %u addr 0x%x:", priv->dbg_table, priv->dbg_index);
	for (i = 0; i < priv->dbg_words; i++)
		seq_printf(s, " 0x%08x", priv->dbg_data[i]);
	seq_putc(s, '\n');
	mutex_unlock(&priv->dbg_lock);

	return 0;
}

static ssize_t dpns_table_write_dbg(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *off)
{
	struct dpns_priv *priv = file_inode(file)->i_private;
	u32 data[DPNS_TABLE_WORDS_MAX] = {}, table, index, words = 4;
	char buf[256], *argv[DPNS_DBG_ARGS_MAX];
	bool wr;
	int argc, ret, i;

	argc = dpns_dbg_parse(ubuf, len, buf, sizeof(buf), argv, ARRAY_SIZE(argv));
	if (argc < 3)
		return argc < 0 ? argc : -EINVAL;
	if (strlen(argv[0]) != 1 || (argv[0][0] != 'r' && argv[0][0] != 'w'))
		return -EINVAL;
	wr = argv[0][0] == 'w';
	if (kstrtou32(argv[1], 0, &table) || table > DPNS_TABLE_ID_MAX ||
	    kstrtou32(argv[2], 0, &index) || index > U16_MAX)
		return -EINVAL;

	if (wr) {
		if (argc < 4)
			return -EINVAL;
		words = argc - 3;
		for (i = 0; i < words; i++)
			if (kstrtou32(argv[3 + i], 0, &data[i]))
				return -EINVAL;
	} else if (argc == 4) {
		if (kstrtou32(argv[3], 0, &words) || !words ||
		    words > DPNS_TABLE_WORDS_MAX)
			return -EINVAL;
	} else if (argc > 4) {
		return -EINVAL;
	}

	if (wr)
		ret = dpns_table_write(priv, table, index, data, words);
	else
		ret = dpns_table_read(priv, table, index, data, words);
	if (ret)
		return ret;

	mutex_lock(&priv->dbg_lock);
	priv->dbg_table = table;
	priv->dbg_index = index;
	priv->dbg_words = words;
	memcpy(priv->dbg_data, data, sizeof(data));
	mutex_unlock(&priv->dbg_lock);

	return len;
}

static int dpns_table_open(struct inode *inode, struct file *file)
{
	return single_open(file, dpns_table_show, inode->i_private);
}

static const struct file_operations dpns_table_fops = {
	.owner		= THIS_MODULE,
	.open		= dpns_table_open,
	.read		= seq_read,
	.write		= dpns_table_write_dbg,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int dpns_flows_show(struct seq_file *s, void *unused)
{
	dpns_nat_show(s->private, s);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dpns_flows);

static int dpns_acl_dbg_show(struct seq_file *s, void *unused)
{
	dpns_acl_show(s->private, s);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dpns_acl_dbg);

void dpns_debugfs_init(struct dpns_priv *priv)
{
	priv->debugfs = debugfs_create_dir("dpns", NULL);
	debugfs_create_file("mib", 0400, priv->debugfs, priv, &dpns_mib_fops);
	debugfs_create_file("regs", 0600, priv->debugfs, priv, &dpns_regs_fops);
	debugfs_create_file("table", 0600, priv->debugfs, priv, &dpns_table_fops);
	debugfs_create_file("flows", 0400, priv->debugfs, priv, &dpns_flows_fops);
	debugfs_create_file("acl", 0400, priv->debugfs, priv, &dpns_acl_dbg_fops);
}

void dpns_debugfs_exit(struct dpns_priv *priv)
{
	debugfs_remove_recursive(priv->debugfs);
	priv->debugfs = NULL;
}
