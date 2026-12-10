/*
 *  Copyright (C) 2026 Jonas Jelonek <jonas@jonasjelonek.de>
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License version 2 as published
 *  by the Free Software Foundation.
 *
 */

#define pr_fmt(fmt)	KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/magic.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/byteorder/generic.h>

#include "mtdsplit.h"

static int
mtdsplit_parse_erofs(struct mtd_info *master,
		     const struct mtd_partition **pparts,
		     struct mtd_part_parser_data *data)
{
	struct mtd_partition *part;
	struct mtd_info *parent_mtd;
	u64 part_offset, data_offset, data_size;
	size_t erofs_len;
	int err;

	err = mtd_get_erofs_len(master, 0, &erofs_len);
	if (err)
		return err;

	parent_mtd = mtd_get_master(master);
	part_offset = mtdpart_get_offset(master);

	data_offset = mtd_roundup_to_eb(part_offset + erofs_len,
				      parent_mtd) - part_offset;
	if (data_offset >= master->size)
		return -ENOENT;

	data_size = mtd_rounddown_to_eb(master->size - data_offset, master);
	if (!data_size)
		return -ENOENT;

	part = kzalloc(sizeof(*part), GFP_KERNEL);
	if (!part) {
		pr_alert("unable to allocate memory for \"%s\" partition\n",
			 ROOTFS_SPLIT_NAME);
		return -ENOMEM;
	}

	part->name = ROOTFS_SPLIT_NAME;
	part->offset = data_offset;
	part->size = data_size;

	*pparts = part;
	return 1;
}

static struct mtd_part_parser mtdsplit_erofs_parser = {
	.owner = THIS_MODULE,
	.name = "erofs-split",
	.parse_fn = mtdsplit_parse_erofs,
	.type = MTD_PARSER_TYPE_ROOTFS,
};

module_mtd_part_parser(mtdsplit_erofs_parser);
