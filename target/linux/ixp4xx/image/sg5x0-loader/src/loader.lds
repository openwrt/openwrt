/* SPDX-License-Identifier: GPL-2.0-only */

OUTPUT_ARCH(arm)
ENTRY(_start)

/* The boot loader puts the payload here, and copies this much of it */
LOAD_ADDR = 0x01600000;
LOAD_SIZE = 0x00100000;

/* Offset of the payload in the image, must match the image header */
HEADER_SIZE = 0x1000;

/* The "image" partition, seen through chip select 0 */
FLASH_IMAGE = 0x50120000;

/* The rest of the payload: where it is in flash, and where it goes */
FLASH_REST = FLASH_IMAGE + HEADER_SIZE + LOAD_SIZE;
RAM_REST = LOAD_ADDR + LOAD_SIZE;

SECTIONS
{
	. = LOAD_ADDR - HEADER_SIZE;
	.header : {
		_image_start = .;
		KEEP(*(.header))
		. = HEADER_SIZE;
	}

	.text : {
		*(.text)
		_loader_end = .;
	}

	.kernel : {
		KEEP(*(.kernel))
		_image_end = .;
	}

	/DISCARD/ : { *(.ARM.attributes) *(.note*) *(.comment) }
}

ASSERT(_start == LOAD_ADDR, "the loader does not start at its load address")
ASSERT(_loader_end <= LOAD_ADDR + LOAD_SIZE,
       "the loader does not fit into the part loaded by the boot loader")
ASSERT(_image_end - _image_start <= MAX_SIZE,
       "the kernel is too big for the space reserved in flash")
