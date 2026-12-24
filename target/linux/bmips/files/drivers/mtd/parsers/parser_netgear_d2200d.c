// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Parser for the Westell-origin firmware container used on the
 * NETGEAR D2200D (BCM6318).
 *
 * The bootloader is pointed at a fixed application base and expects a
 * container made of a top level header followed by two image headers whose
 * payload lengths are stored in the headers themselves:
 *
 *   0x000  top level header (type, copy name, image length, checksums)
 *   0x0d0  image header, application type "A_MainApp"
 *   0x174  kernel payload (load/entry/size header + LZMA stream + padding)
 *   X      image header, application type "A_ROOTFS"
 *   X+0xa4 squashfs payload
 *
 * X is derived from the kernel image length, so the kernel/rootfs boundary
 * moves with the size of the kernel and cannot be described with a static
 * fixed-partitions table.
 *
 * The final 64 KiB erase block of flash (0xff0000-0xffffff, the stock update
 * vector is at 0xfffffc) is reserved: it stays in the firmware master
 * partition so sysupgrade writes it, but is excluded from the rootfs and
 * rootfs_data partitions.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/byteorder/generic.h>

#define NETGEAR_D2200D_NR_PARTS		2

#define NETGEAR_D2200D_TOP_HDR_SIZE		0xD0
#define NETGEAR_D2200D_IMAGE_HDR_SIZE		0xA4
#define NETGEAR_D2200D_IMAGE_HDR_OFF		0xD0
#define NETGEAR_D2200D_MAIN_PAYLOAD_OFF	0x174
#define NETGEAR_D2200D_MAIN_APP_TYPE		"A_MainApp"
#define NETGEAR_D2200D_ROOTFS_APP_TYPE		"A_ROOTFS"
#define NETGEAR_D2200D_SIGNATURE		"OpenWrt UPG"
#define NETGEAR_D2200D_KERNEL_PART_NAME	"kernel"
#define NETGEAR_D2200D_ROOTFS_PART_NAME	"rootfs"
#define NETGEAR_D2200D_ROOTFS_RESERVED_TAIL	0x10000

#define SQUASHFS_MAGIC_LE		0x73717368

struct netgear_d2200d_top_hdr {
	__be16 version;
	__be16 size;
	char signature[32];
	char copy_name[32];
	char fw_version[16];
	char date[32];
	char description[40];
	char new_name[40];
	__be32 image_length;
	__be32 image_checksum;
	__be32 header_checksum;
} __packed;

struct netgear_d2200d_image_hdr {
	__be16 version;
	__be16 size;
	char app_type[16];
	char fw_version[16];
	char date[32];
	char description[40];
	char new_name[40];
	__be32 load_addr;
	__be32 image_length;
	__be32 inflated_length;
	__be32 header_checksum;
} __packed;

static int netgear_d2200d_read_hdr(struct mtd_info *master, loff_t offset,
			    void *buf, size_t len)
{
	size_t retlen = 0;
	int err;

	err = mtd_read(master, offset, len, &retlen, buf);
	if (err)
		return err;

	return retlen == len ? 0 : -EIO;
}

static int netgear_d2200d_parse(struct mtd_info *master,
			 const struct mtd_partition **pparts,
			 struct mtd_part_parser_data *data)
{
	struct netgear_d2200d_top_hdr top;
	struct netgear_d2200d_image_hdr main_hdr, rootfs_hdr;
	struct mtd_partition *parts;
	size_t rootfs_offset;
	u32 main_len;
	__le32 magic;

	if (master->size < NETGEAR_D2200D_MAIN_PAYLOAD_OFF + NETGEAR_D2200D_IMAGE_HDR_SIZE)
		return -EINVAL;

	if (netgear_d2200d_read_hdr(master, 0, &top, sizeof(top)))
		return -EINVAL;

	if (be16_to_cpu(top.version) != 1 ||
	    be16_to_cpu(top.size) != NETGEAR_D2200D_TOP_HDR_SIZE)
		return -EINVAL;

	if (memcmp(top.signature, NETGEAR_D2200D_SIGNATURE, sizeof(NETGEAR_D2200D_SIGNATURE) - 1))
		return -EINVAL;

	if (netgear_d2200d_read_hdr(master, NETGEAR_D2200D_IMAGE_HDR_OFF, &main_hdr,
			     sizeof(main_hdr)))
		return -EINVAL;

	if (be16_to_cpu(main_hdr.version) != 1 ||
	    be16_to_cpu(main_hdr.size) != NETGEAR_D2200D_IMAGE_HDR_SIZE)
		return -EINVAL;

	if (memcmp(main_hdr.app_type, NETGEAR_D2200D_MAIN_APP_TYPE,
		   sizeof(NETGEAR_D2200D_MAIN_APP_TYPE) - 1))
		return -EINVAL;

	main_len = be32_to_cpu(main_hdr.image_length);
	if (!main_len || main_len > master->size - NETGEAR_D2200D_MAIN_PAYLOAD_OFF)
		return -EINVAL;

	rootfs_offset = NETGEAR_D2200D_MAIN_PAYLOAD_OFF + main_len;
	if (rootfs_offset > master->size ||
	    master->size - rootfs_offset < NETGEAR_D2200D_IMAGE_HDR_SIZE)
		return -EINVAL;

	if (netgear_d2200d_read_hdr(master, rootfs_offset, &rootfs_hdr,
			     sizeof(rootfs_hdr)))
		return -EINVAL;

	if (be16_to_cpu(rootfs_hdr.version) != 1 ||
	    be16_to_cpu(rootfs_hdr.size) != NETGEAR_D2200D_IMAGE_HDR_SIZE)
		return -EINVAL;

	if (memcmp(rootfs_hdr.app_type, NETGEAR_D2200D_ROOTFS_APP_TYPE,
		   sizeof(NETGEAR_D2200D_ROOTFS_APP_TYPE) - 1))
		return -EINVAL;

	rootfs_offset += NETGEAR_D2200D_IMAGE_HDR_SIZE;

	/* squashfs has to live on an erase block boundary */
	if (rootfs_offset & (master->erasesize - 1))
		return -EINVAL;

	if (rootfs_offset >= master->size ||
	    master->size - rootfs_offset <= NETGEAR_D2200D_ROOTFS_RESERVED_TAIL)
		return -EINVAL;

	if (netgear_d2200d_read_hdr(master, rootfs_offset, &magic, sizeof(magic)))
		return -EINVAL;

	if (le32_to_cpu(magic) != SQUASHFS_MAGIC_LE)
		return -EINVAL;

	parts = kcalloc(NETGEAR_D2200D_NR_PARTS, sizeof(*parts), GFP_KERNEL);
	if (!parts)
		return -ENOMEM;

	parts[0].name = NETGEAR_D2200D_KERNEL_PART_NAME;
	parts[0].offset = 0;
	parts[0].size = rootfs_offset;

	parts[1].name = NETGEAR_D2200D_ROOTFS_PART_NAME;
	parts[1].offset = rootfs_offset;
	parts[1].size = master->size - rootfs_offset - NETGEAR_D2200D_ROOTFS_RESERVED_TAIL;

	pr_info("kernel at 0x0 (%#llx), rootfs at %#llx (%#llx), reserved tail %#lx\n",
		(unsigned long long)parts[0].size, (unsigned long long)rootfs_offset,
		(unsigned long long)parts[1].size,
		(unsigned long)NETGEAR_D2200D_ROOTFS_RESERVED_TAIL);

	*pparts = parts;
	return NETGEAR_D2200D_NR_PARTS;
}

static const struct of_device_id netgear_d2200d_of_match[] = {
	{ .compatible = "netgear,d2200d-firmware" },
	{ }
};
MODULE_DEVICE_TABLE(of, netgear_d2200d_of_match);

static struct mtd_part_parser netgear_d2200d_parser = {
	.owner = THIS_MODULE,
	.name = "netgear-d2200d-fw",
	.of_match_table = netgear_d2200d_of_match,
	.parse_fn = netgear_d2200d_parse,
};

module_mtd_part_parser(netgear_d2200d_parser);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NETGEAR D2200D firmware container parser");
