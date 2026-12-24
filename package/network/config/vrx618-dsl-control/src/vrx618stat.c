// SPDX-License-Identifier: GPL-2.0-only
/*
 * vrx618stat - reads values of a VRX618/VRX619 line which are too big or too
 * rarely needed for the status file of vrx618d, and prints them as JSON.
 *
 * It only sends read messages through the PMI driver and can run next to
 * vrx618d: the driver handles one message at a time.
 *
 *   vrx618stat statistics   bits, SNR, QLN and HLOG per subcarrier, in the
 *                           shape of "ubus call dsl statistics"
 *   vrx618stat farend       the inventory of the other end as a JSON member
 *                           "atu_c":{...}
 *
 * What is known about the messages (numbers are those of the firmware, the
 * open headers of the VRX518 driver describe the same family with the two
 * bytes of the number swapped):
 *
 *   0x03C8 / 0x03C9   band limits upstream / downstream: number of bands,
 *                     0, then first and last subcarrier of each band
 *   0x0318 / 0x0317   bits per subcarrier upstream / downstream, one byte
 *                     each, the offset field of the message is the first
 *                     subcarrier, the payload the number of bytes (max 128)
 *   0x030B            SNR per subcarrier downstream, 16 bit, dB * 256,
 *                     0x8000 = none; a table of the subcarriers of the bands
 *                     only, the offset counts bytes in it
 *   0x034D            QLN downstream per group of subcarriers, one byte,
 *                     -23 dBm/Hz - value / 2, 0xFF = none, 512 groups
 *   0x034B            HLOG downstream per group, 16 bit, 6 dB - value / 10,
 *                     0x3FF = none, 512 groups; the offset counts bytes
 *   0x0341, 0x033C,   vendor id (G.994.1), system vendor id, version and
 *   0x033D, 0x033E    serial number of the other end
 *
 * The upstream values of SNR, QLN and HLOG are measured by the other end and
 * arrive as events, which only vrx618d receives: it keeps them in a file,
 * 512 groups each, which is read here.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "drv_dsl_pmi_interface.h"

#define MAX_WORDS	248
#define MAX_TONES	8192
#define MAX_BANDS	8
#define GROUPS		512

static int fd = -1;

/* Sends a read message. Returns the bytes of the answer, <0 on error. */
static int msg(unsigned id, unsigned offset, unsigned nbytes, unsigned short *ack)
{
	struct dsl_pmi_ioctl_dev_message_send_s a;
	unsigned short req = nbytes, abuf[MAX_WORDS];

	memset(&a, 0, sizeof(a));
	memset(abuf, 0, sizeof(abuf));
	a.cntrl.nlength = sizeof(a);
	a.wrmsg.cntrl.nlength = sizeof(a.wrmsg);
	a.wrmsg.msgid = id;
	a.wrmsg.offset = offset;
	a.wrmsg.ppayload = &req;
	a.wrmsg.paylsize_byte = 2;
	a.wrmsg.paylbufsize_byte = 2;
	a.ackmsg.cntrl.nlength = sizeof(a.ackmsg);
	a.ackmsg.ppayload = abuf;
	a.ackmsg.paylsize_byte = sizeof(abuf);
	a.ackmsg.paylbufsize_byte = sizeof(abuf);
	if (ioctl(fd, FIO_DSL_PMI_OP_MSG_SEND, &a) < 0 || a.cntrl.nerror || a.ackmsg.ret_code)
		return -1;
	memcpy(ack, abuf, sizeof(abuf));
	return a.ackmsg.paylsize_byte;
}

struct bands {
	unsigned n, first[MAX_BANDS], last[MAX_BANDS];
};

static void bands_get(unsigned id, struct bands *b)
{
	unsigned short a[MAX_WORDS];
	unsigned i;
	int n = msg(id, 0, 0x18, a);

	b->n = 0;
	if (n < 8)
		return;
	for (i = 0; i < a[0] && i < MAX_BANDS && 4 + 4 * i + 4 <= (unsigned)n; i++) {
		unsigned f = a[2 + 2 * i], l = a[3 + 2 * i];

		if (l < f || l >= MAX_TONES)
			break;
		b->first[b->n] = f;
		b->last[b->n] = l;
		b->n++;
	}
}

/* Group size of the values per group: the smallest power of two with which
 * the highest subcarrier of the direction fits into 512 groups.
 */
static unsigned group_size(const struct bands *b)
{
	unsigned gs = 1, top = b->n ? b->last[b->n - 1] : 0;

	while (top / gs >= GROUPS)
		gs *= 2;
	return gs;
}

static void print_bits(const char *dir, unsigned id, const struct bands *b, unsigned tones)
{
	static unsigned char bits[MAX_TONES];
	unsigned short a[MAX_WORDS];
	unsigned i, t;

	memset(bits, 0, sizeof(bits));
	for (i = 0; i < b->n; i++) {
		for (t = b->first[i]; t <= b->last[i];) {
			unsigned n = b->last[i] - t + 1, k;

			if (n > 128)
				n = 128;
			if (msg(id, t, n, a) < (int)n)
				break;
			for (k = 0; k < n; k++)
				bits[t + k] = (a[k / 2] >> (8 * (k & 1))) & 0xff;
			t += n;
		}
	}
	printf("\"%s\":{\"groupsize\":1,\"groups\":%u,\"data\":[", dir, tones);
	for (t = 0; t < tones; t++)
		printf("%s%u", t ? "," : "", bits[t]);
	printf("]}");
}

static void print_snr_ds(const struct bands *b, unsigned tones)
{
	static short snr[MAX_TONES];
	static unsigned char have[MAX_TONES];
	unsigned short a[MAX_WORDS];
	unsigned i, t, pos = 0;

	/* The table holds only the subcarriers of the bands, one band after
	 * the other, and the offset counts bytes in it.
	 */
	memset(have, 0, sizeof(have));
	for (i = 0; i < b->n; i++) {
		for (t = b->first[i]; t <= b->last[i];) {
			unsigned n = b->last[i] - t + 1, k;

			if (n > 244)
				n = 244;
			if (msg(0x030B, pos * 2, n * 2, a) < (int)(n * 2))
				goto out;
			pos += n;
			for (k = 0; k < n; k++) {
				if (a[k] == 0x8000)
					continue;
				snr[t + k] = (short)a[k];
				have[t + k] = 1;
			}
			t += n;
		}
	}
out:
	printf("\"downstream\":{\"groupsize\":1,\"groups\":%u,\"data\":[", tones);
	for (t = 0; t < tones; t++) {
		if (have[t])
			printf("%s%.1f", t ? "," : "", snr[t] / 256.0);
		else
			printf("%snull", t ? "," : "");
	}
	printf("]}");
}

/* kind 0: QLN, one byte per group; kind 1: HLOG, one word per group */
static void print_groups_ds(unsigned id, int kind, unsigned gs)
{
	static unsigned short v[GROUPS];
	static unsigned char have[GROUPS];
	unsigned short a[MAX_WORDS];
	unsigned g, k;

	memset(have, 0, sizeof(have));
	for (g = 0; g < GROUPS;) {
		unsigned n = GROUPS - g, per = kind ? 244 : 488;

		if (n > per)
			n = per;
		/* the offset counts bytes */
		if (msg(id, kind ? g * 2 : g, kind ? n * 2 : n, a) < (int)(kind ? n * 2 : n))
			break;
		for (k = 0; k < n; k++) {
			unsigned x = kind ? a[k] : (a[k / 2] >> (8 * (k & 1))) & 0xff;

			if (x == (kind ? 0x3FFu : 0xFFu))
				continue;
			v[g + k] = x;
			have[g + k] = 1;
		}
		g += n;
	}
	printf("\"downstream\":{\"groupsize\":%u,\"groups\":%u,\"data\":[", gs, GROUPS);
	for (g = 0; g < GROUPS; g++) {
		if (!have[g])
			printf("%snull", g ? "," : "");
		else if (kind)
			printf("%s%.1f", g ? "," : "", 6.0 - v[g] / 10.0);
		else
			printf("%s%.1f", g ? "," : "", -23.0 - v[g] / 2.0);
	}
	printf("]}");
}

/* The LuCI page stops on an empty list, so one empty entry at least. */
#define EMPTY_UP "\"upstream\":{\"groupsize\":1,\"groups\":1,\"data\":[null]}"

#define US_FILE "/var/run/vrx618/upstream_params"

static short us_val[3][GROUPS];	/* 0 HLOG, 1 QLN, 2 SNR; -1 none */
static unsigned us_have;

static void us_read(void)
{
	static const char *const name[3] = { "hlog", "qln", "snr" };
	static char line[8192];
	FILE *f = fopen(US_FILE, "r");
	unsigned k, i;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *p = line, *e;

		for (k = 0; k < 3; k++)
			if (!strncmp(line, name[k], strlen(name[k])) &&
			    line[strlen(name[k])] == ' ')
				break;
		if (k == 3)
			continue;
		p += strlen(name[k]);
		for (i = 0; i < GROUPS; i++) {
			long v = strtol(p, &e, 10);

			if (e == p)
				break;
			us_val[k][i] = v < 0 || v > 0x3FF ? -1 : (short)v;
			p = e;
		}
		if (i == GROUPS)
			us_have |= 1u << k;
	}
	fclose(f);
}

/* kind 0 HLOG, 1 QLN, 2 SNR */
static void print_groups_us(unsigned kind, unsigned gs)
{
	unsigned g;

	if (!(us_have & (1u << kind))) {
		printf(EMPTY_UP);
		return;
	}
	printf("\"upstream\":{\"groupsize\":%u,\"groups\":%u,\"data\":[", gs, GROUPS);
	for (g = 0; g < GROUPS; g++) {
		int v = us_val[kind][g];
		double x = kind == 0 ? 6.0 - v / 10.0 :
			   kind == 1 ? -23.0 - v / 2.0 : -32.0 + v / 2.0;

		/* an SNR of 0 dB and less stands at the edges of the bands */
		if (v < 0 || (kind == 2 && x <= 0))
			printf("%snull", g ? "," : "");
		else
			printf("%s%.1f", g ? "," : "", x);
	}
	printf("]}");
}

static void print_bands(const char *dir, const struct bands *b)
{
	unsigned i;

	printf("\"%s\":{\"limits\":[", dir);
	for (i = 0; i < b->n; i++)
		printf("%s{\"first\":%u,\"last\":%u}", i ? "," : "", b->first[i], b->last[i]);
	printf("]}");
}

static int statistics(void)
{
	struct bands ds, us;
	unsigned tones, gs, gs_us;

	bands_get(0x03C9, &ds);
	bands_get(0x03C8, &us);
	if (!ds.n) {
		/* no line: four empty diagrams */
		puts("{\"bits\":{\"downstream\":{\"groupsize\":1,\"groups\":1,\"data\":[null]}," EMPTY_UP "},"
		     "\"snr\":{\"downstream\":{\"groupsize\":1,\"groups\":1,\"data\":[null]}," EMPTY_UP "},"
		     "\"qln\":{\"downstream\":{\"groupsize\":1,\"groups\":1,\"data\":[null]}," EMPTY_UP "},"
		     "\"hlog\":{\"downstream\":{\"groupsize\":1,\"groups\":1,\"data\":[null]}," EMPTY_UP "}}");
		return 0;
	}
	tones = ds.last[ds.n - 1] >= 4096 ? 8192 : 4096;
	gs = group_size(&ds);
	gs_us = group_size(&us);
	us_read();

	printf("{\"bits\":{");
	print_bits("downstream", 0x0317, &ds, tones);
	putchar(',');
	print_bits("upstream", 0x0318, &us, tones);
	printf("},\"snr\":{");
	print_snr_ds(&ds, tones);
	putchar(',');
	print_groups_us(2, gs_us);
	printf("},\"qln\":{");
	print_groups_ds(0x034D, 0, gs);
	putchar(',');
	print_groups_us(1, gs_us);
	printf("},\"hlog\":{");
	print_groups_ds(0x034B, 1, gs);
	putchar(',');
	print_groups_us(0, gs_us);
	printf("},\"bands\":{");
	print_bands("downstream", &ds);
	putchar(',');
	print_bands("upstream", &us);
	printf("}}\n");
	return 0;
}

static void print_bytes(const char *name, const unsigned short *a, unsigned nbytes, int comma)
{
	unsigned i;

	printf("\"%s\":[", name);
	for (i = 0; i < nbytes; i++)
		printf("%s%u", i ? "," : "", (a[i / 2] >> (8 * (i & 1))) & 0xff);
	printf("]%s", comma ? "," : "");
}

static int farend(void)
{
	static const struct { const char code[5]; const char *name; } vendors[] = {
		{ "BDCM", "Broadcom" }, { "IFTN", "Infineon" }, { "IKNS", "Ikanos" },
		{ "TSTC", "Texas Instruments" }, { "ALCB", "Alcatel" }, { "GSPN", "Globespan" },
		{ "ANDV", "Analog Devices" }, { "CNXT", "Conexant" }, { "META", "Metanoia" },
	};
	unsigned short a[MAX_WORDS];
	char code[5];
	unsigned i;
	int n = msg(0x0341, 0, 0x20, a);

	if (n < 8) {
		puts("\"atu_c\":{}");
		return 0;
	}
	for (i = 0; i < 4; i++)
		code[i] = (a[1 + i / 2] >> (8 * (i & 1))) & 0x7f;
	code[4] = '\0';
	for (i = 0; i < 4; i++)
		if (code[i] < 0x20 || code[i] == '"' || code[i] == '\\')
			code[i] = '?';

	printf("\"atu_c\":{");
	print_bytes("vendor_id", a, 8, 1);
	for (i = 0; i < sizeof(vendors) / sizeof(vendors[0]); i++)
		if (!strcmp(code, vendors[i].code))
			break;
	printf("\"vendor\":\"%s %u.%u\"", i < sizeof(vendors) / sizeof(vendors[0]) ? vendors[i].name : code,
	       a[3] & 0xff, a[3] >> 8);
	n = msg(0x033C, 0, 0x08, a);
	if (n >= 8) {
		putchar(',');
		print_bytes("system_vendor_id", a, 8, 0);
	}
	n = msg(0x033D, 0, 0x10, a);
	if (n >= 16) {
		putchar(',');
		print_bytes("version", a, 16, 0);
	}
	n = msg(0x033E, 0, 0x20, a);
	if (n >= 32) {
		putchar(',');
		print_bytes("serial", a, 32, 0);
	}
	puts("}");
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/dsl_pmi_dev0";
	int rc;

	if (argc < 2 || (strcmp(argv[1], "statistics") && strcmp(argv[1], "farend"))) {
		fprintf(stderr, "usage: %s statistics | farend\n", argv[0]);
		return 2;
	}
	fd = open(dev, O_RDWR);
	if (fd < 0) {
		/* no driver: still valid output */
		if (!strcmp(argv[1], "farend")) {
			puts("\"atu_c\":{}");
			return 0;
		}
		fprintf(stderr, "%s: %s\n", dev, strerror(errno));
		return 1;
	}
	rc = !strcmp(argv[1], "statistics") ? statistics() : farend();
	close(fd);
	return rc;
}
