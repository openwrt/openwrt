/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Wire protocol between the host and the radio firmware. All little endian.
 *
 * Copyright (C) 2026 Josef H.B. Schneider <git@netpage.dk>
 */
#ifndef RT3352_RADIO_PROTO_H
#define RT3352_RADIO_PROTO_H

#define INIC_ETHERTYPE	0x88b5	/* IEEE 802 local experimental 1 */
#define INIC_VERSION	1	/* also in the name of the firmware file */
#define INIC_HDR	10	/* with Ethernet: 24 bytes, a multiple of 4 */

/*
 * header: u8 version, u8 type, u16 seq, u16 len, u16 a, u16 b
 * The place of the version and of the type and T_HELLO stay the same in all
 * versions, so that the host can tell that the firmware has another one.
 */
#define T_HELLO		0x01	/* chip: snapshot, until a host talks to it */
/*
 * host: a = number of register operations, b = OPS_FRESH. The first one gives
 * the chip its address, which is a secret between both: the chip sends from it
 * and ignores packets for other ones.
 */
#define T_OPS		0x02
#define T_OPS_REPLY	0x03	/* chip: a = operations done, b = status, one u32 each */
/*
 * host: a = TX_*, b = total length, TXWI + frame. The radio does not keep to the
 * order of a ring: it looks for frames for an aggregate behind those of other
 * stations and other TIDs. The results of an aggregate have the packet ID of its
 * first frame, and the chip uses it to find the frames of a block ack. So these
 * bits of the TXWI are fixed: the queue is the ring, and the entry is 1 for QoS
 * data with an even TID, 2 with an odd one, and 3 for all other frames.
 * TID 0 and 3 belong to ring 0, 1 and 2 to ring 1, 4 and 5 to ring 2, 6 and 7 to 3.
 */
#define T_TX		0x10
/*
 * host: like T_TX, but without the start of the frame (TXWI and headers up to
 * the payload). It is the same as in the frame b, which had TX_SAVE set,
 * except for TXWI word 1 and the sequence control: u32, u16, u16 pad, payload
 */
#define T_TX_SHORT	0x13
/* chip: a = offset, b = total length, u16 pad, u32 RXD word 3, then RXWI + frame */
#define T_RX		0x11
/*
 * chip: a = sequence control, b = second byte of the frame control. The start
 * of the frame (RXWI, header, pad and the first bytes of the payload) is the
 * same as in the last T_RX with offset 0, which had the same seq, except for
 * these and the length. Only for QoS data with three addresses.
 */
#define T_RX_SHORT	0x14
/*
 * chip: a = number of results; u32 interrupt bits, u32 starts, then for each
 * result the value of TX_STA_FIFO and the seq of the frame, both u32. The
 * results of a ring come in the order of its frames. Nothing is known about a
 * frame that is left out. Without the valid bit only the ring is set in the
 * value: the frame was not sent, or the radio did not report what became of it.
 * starts has bit ring * TX_SLOTS + slot set if a T_TX_SHORT needed a start that
 * the chip does not have.
 */
#define T_STATUS	0x12

/* operation: u32 address | op, u32 value [, u32 mask, u32 timeout_us for POLL] */
#define OP_READ		0
#define OP_WRITE	1
#define OP_POLL		2	/* until (reg & mask) == value; returns the last read */
#define OP_MASK		3
#define OPS_FRESH	1	/* first request of a new host: forget the last seq */

#define ST_OK		0
#define ST_BADADDR	1
#define ST_TIMEOUT	2
#define ST_SHORT	3

/* T_TX, field a. seq counts the frames of each ring. */
#define TX_RING		0x0003
#define TX_SECOND	0x0010	/* tail of a frame that did not fit into one packet */
#define TX_WIV		0x0100
#define TX_BURST	0x0200
#define TX_MORE_FRAG	0x0400
#define TX_SAVE		0x0800	/* keep the start of this frame in TX_SLOT */
#define TX_SLOT_SHIFT	12
#define TX_SLOTS	8	/* for each ring */
#define TX_START_SHIFT	5	/* T_TX_SHORT: length of the start, see TX_START */
#define TX_START(a)	(44 + 4 * (((a) >> TX_START_SHIFT) & 7))
#define TX_START_MAX	64
#define TX_SHORT	8	/* what T_TX_SHORT has instead */
#define TX_MAX		2040	/* TXWI + frame */

/* largest Ethernet payload, the switch in the chip drops more than 1536 with FCS */
#define INIC_MTU	1518

#define RX_EXTRA	6	/* pad and RXD word in front of the data */
#define RX_CHUNK	1480
#define RX_START	50	/* what T_RX_SHORT leaves out, 6 bytes are payload */
#define MAX_STATUS	32

/* registers of the firmware itself */
/*
 * FW_*, 0: stop. Setting FW_RUN starts with empty rings. While they run, a write
 * with FW_RUN only changes FW_LARGE, and no frame gets lost.
 */
#define FW_CTRL		0x1f000000
#define FW_RUN		1		/* set up and run the rings */
#define FW_LARGE	2		/* packets of INIC_MTU get through */
#define FW_STATS	0x1f000010	/* see enum in main.c */

#define HELLO_REGS	24
#endif
