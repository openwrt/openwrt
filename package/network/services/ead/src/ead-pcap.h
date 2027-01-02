/*
 * Copyright (c) 2001-2003, Adam Dunkels.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * This file was part of the uIP TCP/IP stack.
 *
 */
#ifndef __EAD_PCAP_H
#define __EAD_PCAP_H

#include <net/ethernet.h>
#include <stdint.h>
#include "ead.h"

typedef uint8_t u8_t;
typedef uint16_t u16_t;

/* The UDP and IP headers. */
struct ead_packet {
  struct ether_header eh;
  /* IP header. */
  u8_t vhl,
    tos,
    len[2],
    ipid[2],
    ipoffset[2],
    ttl,
    proto;
  u16_t ipchksum;
  u16_t srcipaddr[2],
    destipaddr[2];

  /* UDP header. */
  u16_t srcport,
    destport;
  u16_t udplen;
  u16_t udpchksum;

  struct ead_msg msg;
} __attribute__((packed));

#define UIP_PROTO_UDP  17
#define UIP_IPH_LEN    20    /* Size of IP header */
#define UIP_UDPH_LEN   8    /* Size of UDP header */
#define UIP_IPUDPH_LEN (UIP_UDPH_LEN + UIP_IPH_LEN)

#endif
