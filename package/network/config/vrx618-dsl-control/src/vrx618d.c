// SPDX-License-Identifier: GPL-2.0-only
/*
 * vrx618d - control daemon for the MaxLinear VRX618/VRX619 DSL chips
 *
 * Brings a DSL line up and keeps it up, using nothing but the ioctl
 * interface of the open PMI driver (drv_dsl_pmi_interface.h):
 *
 *   - sets the driver up and lets it load the chip's firmware
 *   - configures the firmware and activates the line
 *   - tells the datapath driver when the line enters and leaves showtime
 *   - activates the line again when the firmware falls back to "ready"
 *   - writes the state of the line to a JSON file and drives an LED
 *   - notices when the datapath stops moving packets although the line is
 *     in showtime, and restarts first the datapath and then everything
 *
 * The firmware (xcpe_fw.bin, aca_fw.bin in /lib/firmware/09AA) is not part
 * of this program and has to be taken from a vendor's image.
 *
 * Usage: vrx618d [-d device] [-s status.json] [-l led] [-n netdev]
 *                [-i seconds] [-v]
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include "drv_dsl_pmi_interface.h"
#include "vrx618_tables.h"

#define MAX_WORDS		248	/* 496 bytes of payload */

/* Messages that are not in the open header; names are ours. */
#define MSG_MODEM_STATE_GET	0x0200
#define MSG_FAIL_REASON		0x0205	/* event when the line fails */
#define MSG_MODEM_STATE_SET	0x8100
#define MSG_OPERATOR_CONFIG	0x8106
#define MSG_SHOWTIME_START	0x8108	/* 1 when showtime begins, 0 after it has ended */
#define MSG_TX_ERROR_CONTROL	0x8913
#define MSG_TEST_PARAMS_REQUEST	0x835A
#define MSG_LINE_STATUS_US	0x0344
#define MSG_LINE_STATUS_DS	0x0345
#define MSG_BEARER_STATUS_US	0x0602
#define MSG_BEARER_STATUS_DS	0x0604
#define MSG_LINE_COUNTERS_NE	0x0A03
#define MSG_LINE_COUNTERS_FE	0x0A05
#define MSG_CHAN_COUNTERS_NE	0x0A09
#define MSG_CHAN_COUNTERS_FE	0x0A0B
#define MSG_SELECTED_PROFILE	0x03CD
#define MSG_TEST_PARAMS_EVT	0x035B	/* event: values measured by the other end */
#define MSG_OLR_STATS_US	0x035F
#define MSG_RTX_PM_DS		0x0A0C	/* retransmission, receiving side here */
#define MSG_RTX_PM_US		0x0A2B
#define MSG_DATAPATH_COUNTERS	0x1333
#define MSG_OLR_STATS_DS	0x0360

/*
 * The modem state is one bit of a 32 bit word (words 0 and 1 of the state
 * message, low word first). The names of the states between "handshake"
 * and "showtime" are guesses from the order they appear in.
 */
#define ST_BOOT		0x00000001
#define ST_RESET	0x00000002
#define ST_READY	0x00000004
#define ST_ACTIVATE	0x00000008	/* what is written to start the handshake */
#define ST_HANDSHAKE	0x00000068	/* 0x8, 0x20, 0x40 */
#define ST_FAIL		0x00000010	/* between two tries, and after a loss */
#define ST_TRAINING	0x00007400	/* 0x400, 0x1000, 0x2000, 0x4000 */
#define ST_PRE_SHOWTIME	0x00010000
#define ST_SHOWTIME	0x00020000
#define ST_NONE		0xffffffff

#define FW_DIR		"/lib/firmware/09AA"

static const char *dev_path = "/dev/dsl_pmi_dev0";
static const char *status_path = "/var/run/vrx618/status.json";
static const char *led_path = "/sys/class/leds/green:dsl";
static const char *netdev = "ptm0";
static const char *dp_stat_path = "/sys/class/dsl_dp/dsl_dp_0/dev_statistic_info";
static int verbose, interval = 5;

static int fd_cmd = -1, fd_evt = -1;
static volatile sig_atomic_t stop, resync;
static unsigned state = ST_NONE;
static double t_showtime;	/* now() when the line came up */
static unsigned n_showtime, n_activate;
static char fw_version[64] = "";
static unsigned short fail_words[12];
static unsigned n_fail_words, n_stall;

/*
 * HLOG, QLN and SNR of the upstream direction are measured by the other end.
 * The firmware fetches them when asked with MSG_TEST_PARAMS_REQUEST (bit 0
 * HLOG, bit 1 QLN, bit 2 SNR) and hands them over in pieces as events:
 *
 *   word 0   bits 0..7 the kind (1, 2, 4), bit 15 last piece, bit 14 nothing
 *            to hand over (seen for the SNR right after the line came up)
 *   word 1   first group of this piece
 *   word 2   last group of this piece
 *   word 3   seen as 1
 *   then     HLOG: 16 bit per group, high byte first, 0x3FF none
 *            QLN, SNR: one byte per group, 0xFF none
 *
 * 512 groups each. They are kept in a file for vrx618stat.
 */
#define US_GROUPS	512
#define US_KINDS	3	/* 0 HLOG, 1 QLN, 2 SNR */
#define SNR_FIRST	120	/* s after the line came up: not there earlier */
#define SNR_AGAIN	900

static const char *us_path = "/var/run/vrx618/upstream_params";
static short us_val[US_KINDS][US_GROUPS];
static unsigned us_have;	/* bit per kind: a whole set has arrived */
static double t_snr_req;
static int us_retry;		/* HLOG and QLN may be asked for once more */

static void say(int prio, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsyslog(prio, fmt, ap);
	va_end(ap);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static const char *state_name(unsigned s)
{
	if (s == ST_NONE)
		return "unknown";
	if (s & ST_SHOWTIME)
		return "showtime";
	if (s & ST_PRE_SHOWTIME)
		return "entering showtime";
	if (s & ST_TRAINING)
		return "training";
	if (s & ST_HANDSHAKE)
		return "handshake";
	if (s & ST_FAIL)
		return "fail";
	if (s & ST_READY)
		return "ready";
	if (s & ST_RESET)
		return "reset";
	if (s & ST_BOOT)
		return "boot";
	return "other";
}

static void led(const char *mode)
{
	char p[160];
	FILE *f;

	snprintf(p, sizeof(p), "%s/trigger", led_path);
	f = fopen(p, "w");
	if (!f)
		return;
	fputs(!strcmp(mode, "blink") ? "timer" : "none", f);
	fclose(f);
	if (!strcmp(mode, "blink"))
		return;
	snprintf(p, sizeof(p), "%s/brightness", led_path);
	f = fopen(p, "w");
	if (!f)
		return;
	fputs(!strcmp(mode, "on") ? "255" : "0", f);
	fclose(f);
}

/* Sends a message and reads its answer. Returns the bytes of the answer, <0 on error. */
static int msg_send(unsigned id, const unsigned short *wr, unsigned nwords, unsigned short *ack)
{
	struct dsl_pmi_ioctl_dev_message_send_s a;
	unsigned short wbuf[MAX_WORDS], abuf[MAX_WORDS];
	int r;

	if (nwords > MAX_WORDS)
		return -1;
	memset(&a, 0, sizeof(a));
	memset(wbuf, 0, sizeof(wbuf));
	memset(abuf, 0, sizeof(abuf));
	memcpy(wbuf, wr, nwords * 2);
	a.cntrl.nlength = sizeof(a);
	a.wrmsg.cntrl.nlength = sizeof(a.wrmsg);
	a.wrmsg.msgid = id;
	a.wrmsg.ppayload = wbuf;
	a.wrmsg.paylsize_byte = nwords * 2;
	a.wrmsg.paylbufsize_byte = nwords * 2;
	a.ackmsg.cntrl.nlength = sizeof(a.ackmsg);
	a.ackmsg.ppayload = abuf;
	a.ackmsg.paylsize_byte = sizeof(abuf);
	a.ackmsg.paylbufsize_byte = sizeof(abuf);

	r = ioctl(fd_cmd, FIO_DSL_PMI_OP_MSG_SEND, &a);
	if (r < 0 || a.cntrl.nerror) {
		say(LOG_ERR, "message %04X failed: %s, nerror=%d, ack nerror=%d", id,
		    r < 0 ? strerror(errno) : "-", a.cntrl.nerror, a.ackmsg.cntrl.nerror);
		return -1;
	}
	if (a.ackmsg.ret_code && verbose)
		say(LOG_DEBUG, "message %04X: firmware returns %04X", id, a.ackmsg.ret_code);
	if (ack)
		memcpy(ack, abuf, sizeof(abuf));
	return a.ackmsg.paylsize_byte;
}

static int send_table(const char *name, const struct vrx618_msg *t, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (msg_send(t[i].id, t[i].w, t[i].nwords, NULL) < 0) {
			say(LOG_ERR, "%s: message %u of %u (%04X) failed", name, i + 1, n, t[i].id);
			return -1;
		}
	return 0;
}

static void note_state(unsigned s, const char *src)
{
	if (s == state)
		return;
	/*
	 * The firmware tries the handshake again and again (0x8, 0x20, 0x10)
	 * until the other end answers: only the first step of a new phase
	 * is worth a line in the log.
	 */
	if (verbose || state == ST_NONE || strcmp(state_name(s), state_name(state))) {
		int retry = (s & (ST_FAIL | ST_HANDSHAKE)) && state != ST_NONE &&
			    (state & (ST_FAIL | ST_HANDSHAKE));

		if (verbose || !retry)
			say(LOG_INFO, "state %05X (%s) after %05X [%s]", s, state_name(s),
			    state == ST_NONE ? 0 : state, src);
	}
	state = s;
}

static void us_write(void)
{
	static const char *const name[US_KINDS] = { "hlog", "qln", "snr" };
	char tmp[256];
	unsigned k, i;
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.new", us_path);
	f = fopen(tmp, "w");
	if (!f)
		return;
	for (k = 0; k < US_KINDS; k++) {
		if (!(us_have & (1u << k)))
			continue;
		fputs(name[k], f);
		for (i = 0; i < US_GROUPS; i++)
			fprintf(f, " %d", us_val[k][i]);
		fputc('\n', f);
	}
	fclose(f);
	rename(tmp, us_path);
}

static void us_forget(void)
{
	us_have = 0;
	unlink(us_path);
}

static const char *const us_name[] = { "HLOG", "QLN", "SNR" };

static void test_params_evt(const unsigned short *w, unsigned nbytes)
{
	unsigned kind, k, first, last, i, n;

	if (nbytes < 6)
		return;
	kind = w[0] & 0xff;
	k = kind == 1 ? 0 : kind == 2 ? 1 : kind == 4 ? 2 : US_KINDS;
	if (k == US_KINDS)
		return;
	if (w[0] & 0x4000) {
		say(LOG_INFO, "upstream %s of the other end: the firmware has none (%04X)",
		    us_name[k], w[0]);
		return;
	}
	if (nbytes < 8)
		return;
	if (w[1] == 0)
		say(LOG_INFO, "upstream %s of the other end: first piece", us_name[k]);
	first = w[1];
	last = w[2];
	if (first == 0) {
		for (i = 0; i < US_GROUPS; i++)
			us_val[k][i] = -1;
	}
	n = (nbytes - 8) / (k == 0 ? 2 : 1);
	for (i = 0; i < n && first + i <= last && first + i < US_GROUPS; i++) {
		unsigned v;

		if (k == 0) {
			v = ((w[4 + i] & 0xff) << 8) | (w[4 + i] >> 8);
			us_val[k][first + i] = v == 0x3FF ? -1 : (short)v;
		} else {
			v = (w[4 + i / 2] >> (8 * (i & 1))) & 0xff;
			us_val[k][first + i] = v == 0xFF ? -1 : (short)v;
		}
	}
	if (w[0] & 0x8000) {
		if (!(us_have & (1u << k)))
			say(LOG_INFO, "upstream %s of the other end received", us_name[k]);
		us_have |= 1u << k;
		us_write();
	}
}

static void drain_events(int timeout_ms)
{
	struct pollfd p = { .fd = fd_evt, .events = POLLIN };
	unsigned short payl[MAX_WORDS];
	double end = now() + timeout_ms / 1000.0;

	for (;;) {
		struct dsl_pmi_ioctl_dev_message_s m;
		int left = (int)((end - now()) * 1000);

		if (stop || poll(&p, 1, left > 0 ? left : 0) <= 0) {
			if (stop || now() >= end)
				break;
			continue;
		}
		memset(&m, 0, sizeof(m));
		memset(payl, 0, sizeof(payl));
		m.cntrl.nlength = sizeof(m);
		m.ppayload = payl;
		m.paylsize_byte = sizeof(payl);
		m.paylbufsize_byte = sizeof(payl);
		if (ioctl(fd_evt, FIO_DSL_PMI_OP_AUTOMSG_READ, &m) < 0)
			return;
		if (!m.paylsize_byte && !m.msgid)
			return;
		if (m.msgid == MSG_MODEM_STATE_GET && m.paylsize_byte >= 4) {
			note_state(payl[0] | ((unsigned)payl[1] << 16), "event");
		} else if (m.msgid == MSG_FAIL_REASON) {
			n_fail_words = m.paylsize_byte / 2;
			if (n_fail_words > sizeof(fail_words) / sizeof(fail_words[0]))
				n_fail_words = sizeof(fail_words) / sizeof(fail_words[0]);
			memcpy(fail_words, payl, n_fail_words * 2);
		} else if (m.msgid == MSG_TEST_PARAMS_EVT) {
			test_params_evt(payl, m.paylsize_byte);
		}
	}
}

static int state_get(void)
{
	unsigned short req = 6, ack[MAX_WORDS];
	int n = msg_send(MSG_MODEM_STATE_GET, &req, 1, ack);

	if (n < 4)
		return -1;
	note_state(ack[0] | ((unsigned)ack[1] << 16), "poll");
	return 0;
}

static int state_set(unsigned s)
{
	unsigned short w[2] = { s, 0 };

	return msg_send(MSG_MODEM_STATE_SET, w, 2, NULL) < 0 ? -1 : 0;
}

/* Waits until the state has one of the bits in mask. */
static int wait_state(unsigned mask, int sec)
{
	double end = now() + sec;

	while (!stop && now() < end) {
		drain_events(100);
		if (state_get() == 0 && (state & mask))
			return 0;
	}
	if (!stop)
		say(LOG_ERR, "state %05X not reached in %d s, still %05X", mask, sec,
		    state == ST_NONE ? 0 : state);
	return -1;
}

static int dp_state_set(unsigned st, unsigned tc)
{
	struct dsl_pmi_ioctl_dp_dev_cfg_state_s a;

	memset(&a, 0, sizeof(a));
	a.cntrl.nlength = sizeof(a);
	a.dp_dev_cfg_state = st;
	a.dp_dev_tc_mode = tc;
	if (ioctl(fd_cmd, FIO_DSL_PMI_DP_DEV_CFG_STATE_SET, &a) < 0 || a.cntrl.nerror) {
		say(LOG_ERR, "datapath state %u: %s, nerror=%d, dp=%d", st, strerror(errno),
		    a.cntrl.nerror, a.dp_op_nerror);
		return -1;
	}
	return 0;
}

static int dp_showtime(unsigned on)
{
	struct dsl_pmi_ioctl_dp_showtime_cfg_s a;

	memset(&a, 0, sizeof(a));
	a.cntrl.nlength = sizeof(a);
	a.dp_showtime_cfg = on;
	if (ioctl(fd_cmd, FIO_DSL_PMI_DP_SHOWTIME_STATE_SET, &a) < 0 || a.cntrl.nerror) {
		say(LOG_ERR, "datapath showtime %u: %s, nerror=%d, dp=%d", on, strerror(errno),
		    a.cntrl.nerror, a.dp_op_nerror);
		return -1;
	}
	return 0;
}

static int driver_init(void)
{
	struct dsl_pmi_ioctl_drv_config_set_s d;
	struct dsl_pmi_ioctl_dev_config_s c;
	struct dsl_pmi_ioctl_dev_auto_msg_ctrl_s e;
	struct dsl_pmi_ioctl_dev_fw_download_s f;

	memset(&d, 0, sizeof(d));
	d.cntrl.nlength = sizeof(d);
	d.n_used_devices = 1;
	d.drvcmd_last = DSL_PMI_IOCTL_DRV_CMD_LAST_ENTRY;
	d.devcmd_last = DSL_PMI_IOCTL_DEV_CMD_LAST_ENTRY;
	d.opcmd_last = DSL_PMI_IOCTL_OP_CMD_LAST_ENTRY;
	d.dpcmd_last = DSL_PMI_IOCTL_DP_CMD_LAST_ENTRY;
	d.drrcmd_last = DSL_PMI_IOCTL_DRR_CMD_LAST_ENTRY;
	if (ioctl(fd_cmd, FIO_DSL_PMI_DRV_CONFIG_SET, &d) < 0 || d.cntrl.nerror) {
		say(LOG_ERR, "driver setup: %s, nerror=%d (driver not freshly loaded?)",
		    strerror(errno), d.cntrl.nerror);
		return -1;
	}
	memset(&c, 0, sizeof(c));
	c.cntrl.nlength = sizeof(c);
	c.pcie_devif_num = 0;
	c.n_irq = 99;	/* the driver polls the chip itself */
	if (ioctl(fd_cmd, FIO_DSL_PMI_DEV_CONFIG_SET, &c) < 0 || c.cntrl.nerror) {
		say(LOG_ERR, "device setup: %s, nerror=%d", strerror(errno), c.cntrl.nerror);
		return -1;
	}
	fd_evt = open(dev_path, O_RDWR);
	if (fd_evt < 0) {
		say(LOG_ERR, "%s: %s", dev_path, strerror(errno));
		return -1;
	}
	memset(&e, 0, sizeof(e));
	e.cntrl.nlength = sizeof(e);
	e.n_evt_buffers = 8;	/* the pieces of the upstream values come in a row */
	e.devicemsg_mask = 1;
	if (ioctl(fd_evt, FIO_DSL_PMI_DEV_AUTOMSG_CTRL_SET, &e) < 0 || e.cntrl.nerror) {
		say(LOG_ERR, "event setup: %s, nerror=%d", strerror(errno), e.cntrl.nerror);
		return -1;
	}
	/* No image passed: the driver loads xcpe_fw.bin through request_firmware. */
	memset(&f, 0, sizeof(f));
	f.cntrl.nlength = sizeof(f);
	if (ioctl(fd_cmd, FIO_DSL_PMI_DEV_FW_DOWNLOAD, &f) < 0 || f.cntrl.nerror) {
		say(LOG_ERR, "firmware download: %s, nerror=%d", strerror(errno), f.cntrl.nerror);
		return -1;
	}
	return 0;
}

/* The version is a string like "Rel_V12.9.1.2.1.6" inside the firmware file. */
static void read_fw_version(void)
{
	static const char key[] = "Rel_V";
	char buf[65536];
	size_t n, i, k = 0;
	FILE *f = fopen(FW_DIR "/xcpe_fw.bin", "rb");

	if (!f)
		return;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
		for (i = 0; i < n; i++) {
			if (k < sizeof(key) - 1) {
				k = (buf[i] == key[k]) ? k + 1 : (buf[i] == key[0]);
				continue;
			}
			if ((buf[i] >= '0' && buf[i] <= '9') || buf[i] == '.') {
				size_t l = strlen(fw_version);

				if (l + 1 < sizeof(fw_version)) {
					fw_version[l] = buf[i];
					fw_version[l + 1] = '\0';
				}
				continue;
			}
			fclose(f);
			return;
		}
	}
	fclose(f);
}

struct dir_status {
	unsigned net_rate, act_rate;	/* kbit/s */
	unsigned inp;			/* 0.1 symbols */
	int latn, satn, snr, actatp;	/* 0.1 dB, 0.1 dBm */
	unsigned attndr;		/* bit/s */
	unsigned fecs, es, ses, loss, uas, cv, fec;
	unsigned mineftr;		/* kbit/s, 0 = not known */
	int dp_zero;			/* all data path counters are 0 */
	int bitswap;			/* bit swaps were carried out */
};

static unsigned u32(const unsigned short *w, unsigned i)
{
	return w[i] | ((unsigned)w[i + 1] << 16);
}

/* Reads the values of one direction. Word positions were found by comparing. */
static void read_dir(struct dir_status *d, int downstream)
{
	unsigned short req[2], a[MAX_WORDS];
	unsigned ch;

	memset(d, 0, sizeof(*d));
	req[0] = 0x000E;
	if (msg_send(downstream ? MSG_BEARER_STATUS_DS : MSG_BEARER_STATUS_US, req, 1, a) >= 12) {
		d->net_rate = u32(a, 0);
		d->act_rate = u32(a, 2);
		d->inp = a[5];
	}
	req[0] = 0x002A;
	if (msg_send(downstream ? MSG_LINE_STATUS_DS : MSG_LINE_STATUS_US, req, 1, a) >= 16) {
		d->latn = a[0];
		d->satn = a[1];
		d->snr = (short)a[2];
		d->actatp = (short)a[5];
		d->attndr = u32(a, 6);
	}
	/* near end counters describe the downstream, far end ones the upstream */
	req[0] = downstream ? 0x0070 : 0x004C;
	if (msg_send(downstream ? MSG_LINE_COUNTERS_NE : MSG_LINE_COUNTERS_FE, req, 1, a) >= 24) {
		d->fecs = u32(a, 2);
		d->es = u32(a, 4);
		d->ses = u32(a, 6);
		d->loss = u32(a, 8);
		d->uas = u32(a, 10);
	}
	for (ch = 0; ch < 2; ch++) {
		req[0] = downstream ? 0x0038 : 0x0018;
		req[1] = ch;
		if (msg_send(downstream ? MSG_CHAN_COUNTERS_NE : MSG_CHAN_COUNTERS_FE, req, 2, a) >= 16) {
			d->cv += u32(a, 4);
			d->fec += u32(a, 6);
		}
	}
	/* Retransmission (G.998.4): words 0-1 a time stamp, 2-3 the error
	 * free bits, 4-5 the minimum error free throughput in kbit/s. Only
	 * that one is used: compared with the vendor's daemon on two lines
	 * of values. All ones or 0: no retransmission in this direction.
	 */
	req[0] = 0x0040;
	if (msg_send(downstream ? MSG_RTX_PM_DS : MSG_RTX_PM_US, req, 1, a) >= 12 &&
	    u32(a, 4) != 0xFFFFFFFF)
		d->mineftr = u32(a, 4);
	/* Counters of the data path (TPS-TC) of the near end, per bearer
	 * channel: words 2-3 a time stamp, then the counters. Which word is
	 * which counter is not known, they have always been 0 so far. As long
	 * as all of them are 0, each of them is.
	 */
	if (downstream) {
		d->dp_zero = 1;
		for (ch = 0; ch < 2; ch++) {
			int n, i;

			req[0] = 0x0020;
			req[1] = ch;
			n = msg_send(MSG_DATAPATH_COUNTERS, req, 2, a);
			if (n < 32)
				d->dp_zero = 0;
			for (i = 4; i < n / 2; i++)
				if (a[i])
					d->dp_zero = 0;
		}
	}
	/* word 3: bit swaps carried out. If there were any, bit swapping is on. */
	req[0] = 0x0022;
	if (msg_send(downstream ? MSG_OLR_STATS_DS : MSG_OLR_STATS_US, req, 1, a) >= 8 && a[3])
		d->bitswap = 1;
}

static const char *profile_name(void)
{
	static const char *const names[] = { "8a", "8b", "8c", "8d", "12a", "12b", "17a", "30a", "35b" };
	unsigned short req = 0x000C, a[MAX_WORDS];
	unsigned i;

	if (msg_send(MSG_SELECTED_PROFILE, &req, 1, a) < 4)
		return NULL;
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (a[1] & (1u << i))
			return names[i];
	return NULL;
}

static void json_dir(FILE *f, const char *name, const struct dir_status *d)
{
	/* rates in bit/s; a 64 bit product, and no "0000" for a rate of 0 */
	fprintf(f, "\"%s\":{\"data_rate\":%llu,\"actual_data_rate\":%llu,\"inp\":%.1f,"
		"\"latn\":%.1f,\"satn\":%.1f,\"snr\":%.1f,\"actatp\":%.1f,\"attndr\":%u",
		name, d->net_rate * 1000ULL, d->act_rate * 1000ULL, d->inp / 10.0, d->latn / 10.0, d->satn / 10.0,
		d->snr / 10.0, d->actatp / 10.0, d->attndr);
	if (d->mineftr)
		fprintf(f, ",\"mineftr\":%llu", d->mineftr * 1000ULL);
	if (d->bitswap)
		fputs(",\"bitswap\":true", f);
	fputs("},", f);
}

static void json_err(FILE *f, const char *name, const struct dir_status *d, int last)
{
	fprintf(f, "\"%s\":{\"es\":%u,\"ses\":%u,\"loss\":%u,\"uas\":%u,\"fecs\":%u,"
		"\"cv_c\":%u,\"fec_c\":%u",
		name, d->es, d->ses, d->loss, d->uas, d->fecs, d->cv, d->fec);
	if (d->dp_zero)
		fputs(",\"hec\":0,\"ibe\":0,\"crc_p\":0,\"crcp_p\":0,\"cv_p\":0,\"cvp_p\":0", f);
	fprintf(f, "}%s", last ? "" : ",");
}

static unsigned long long net_stat(const char *name)
{
	char p[160];
	unsigned long long v = 0;
	FILE *f;

	snprintf(p, sizeof(p), "/sys/class/net/%s/statistics/%s", netdev, name);
	f = fopen(p, "r");
	if (f) {
		if (fscanf(f, "%llu", &v) != 1)
			v = 0;
		fclose(f);
	}
	return v;
}

/* "tx stalls" of the datapath driver: how often it saw the chip stop. */
static long dp_stalls(void)
{
	char line[128];
	long v = -1;
	FILE *f = fopen(dp_stat_path, "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "tx stalls:", 10))
			v = atol(line + 10);
	fclose(f);
	return v;
}

/*
 * Counter messages whose layout is not known yet: kept as hex words in the
 * status file, so that they can be compared once they are not zero.
 */
static void json_raw(FILE *f)
{
	static const struct { unsigned short id, n, w[2]; } q[] = {
		{ 0x0A0C, 1, { 0x0040, 0 } }, { 0x0A2B, 1, { 0x0040, 0 } },
		{ 0x0A2D, 1, { 0x0024, 0 } }, { 0x0A2F, 1, { 0x0024, 0 } },
		{ 0x0A2C, 1, { 0x0014, 0 } },
		{ 0x1333, 2, { 0x0020, 0 } }, { 0x1333, 2, { 0x0020, 1 } },
	};
	static char cache[2048];
	static double t_cache;
	unsigned short a[MAX_WORDS];
	size_t len = 0;
	unsigned i;
	int n, k;

	if (!cache[0] || now() - t_cache >= 60) {
		t_cache = now();
		cache[0] = '\0';
		for (i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
			n = msg_send(q[i].id, q[i].w, q[i].n, a);
			len += snprintf(cache + len, sizeof(cache) - len, "%s\"%04X_%u\":\"",
					i ? "," : "", q[i].id, q[i].w[1]);
			for (k = 0; k < n / 2 && len + 6 < sizeof(cache); k++)
				len += snprintf(cache + len, sizeof(cache) - len, "%s%04X",
						k ? " " : "", a[k]);
			if (len + 2 < sizeof(cache))
				len += snprintf(cache + len, sizeof(cache) - len, "\"");
		}
	}
	fprintf(f, ",\"raw\":{%s}", cache);
}

/* Counters of the changes of the bit allocation while the line is up: word 0
 * requested, word 2 rejected, word 3 carried out bit swaps.
 */
static void json_olr(FILE *f)
{
	static const unsigned short req[1] = { 0x0022 };
	unsigned short ds[MAX_WORDS], us[MAX_WORDS];

	if (msg_send(MSG_OLR_STATS_DS, req, 1, ds) < 8 ||
	    msg_send(MSG_OLR_STATS_US, req, 1, us) < 8)
		return;
	fprintf(f, ",\"olr\":{\"downstream\":{\"bitswap\":{\"requested\":%u,\"executed\":%u,\"rejected\":%u}},"
		"\"upstream\":{\"bitswap\":{\"requested\":%u,\"executed\":%u,\"rejected\":%u}}}",
		ds[0], ds[3], ds[2], us[0], us[3], us[2]);
}

/* Writes the status file. In showtime the values are read from the firmware. */
static void write_status(void)
{
	char tmp[256];
	FILE *f;
	int up = state != ST_NONE && (state & ST_SHOWTIME);

	snprintf(tmp, sizeof(tmp), "%s.new", status_path);
	f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "{\"api_version\":\"vrx618d 1\",\"firmware_version\":\"%s\",\"chipset\":\"VRX618/VRX619\","
		"\"state\":\"%s\",\"state_num\":%u,\"fw_state\":\"%05X\",\"up\":%s,\"uptime\":%ld,"
		"\"activations\":%u,\"showtimes\":%u,\"stalls\":%u,"
		"\"power_state\":\"%s\",\"power_state_num\":%d,\"atu_c\":{}",
		fw_version, up ? "Showtime with TC-Layer sync" : state_name(state), up ? 7 : 0,
		state == ST_NONE ? 0 : state, up ? "true" : "false",
		up ? (long)(now() - t_showtime) : 0L, n_activate, n_showtime, n_stall,
		up ? "L0 - Synchronized" : "L3 - No power", up ? 0 : 3);
	if (n_fail_words) {
		unsigned i;

		fputs(",\"last_fail\":\"", f);
		for (i = 0; i < n_fail_words; i++)
			fprintf(f, "%s%04X", i ? " " : "", fail_words[i]);
		fputc('"', f);
	}
	if (up) {
		struct dir_status ds, us;
		const char *p = profile_name();

		read_dir(&ds, 1);
		read_dir(&us, 0);
		if (p)
			fprintf(f, ",\"standard\":\"G.993.2\",\"profile\":\"%s\","
				"\"mode\":\"G.993.2 (VDSL2, Profile %s)\"", p, p);
		fputc(',', f);
		json_dir(f, "downstream", &ds);
		json_dir(f, "upstream", &us);
		fputs("\"errors\":{", f);
		json_err(f, "near", &ds, 0);
		json_err(f, "far", &us, 1);
		fputs("}", f);
		json_olr(f);
		json_raw(f);
	} else {
		fputs(",\"downstream\":{},\"upstream\":{},\"errors\":{\"near\":{},\"far\":{}}", f);
	}
	fputs("}\n", f);
	fclose(f);
	rename(tmp, status_path);
}

/* Configures the line and asks the firmware to bring it up. */
static int activate(void)
{
	if (send_table("activate", vrx618_activate,
		       sizeof(vrx618_activate) / sizeof(vrx618_activate[0])) < 0)
		return -1;
	if (state_set(ST_ACTIVATE) < 0)
		return -1;
	n_activate++;
	say(LOG_INFO, "line activated (%u)", n_activate);
	return 0;
}

static void showtime_enter(void)
{
	static const unsigned short start[2] = { 1, 0 };
	static const unsigned short txerr[6] = { 0x03FF, 0, 0, 0, 0, 0 };
	static const unsigned short tparm[1] = { 0x0007 };

	dp_showtime(1);
	/* what the vendor's daemon sends at this point; not all may be needed */
	msg_send(MSG_SHOWTIME_START, start, 2, NULL);
	msg_send(MSG_TX_ERROR_CONTROL, txerr, 6, NULL);
	msg_send(MSG_TEST_PARAMS_REQUEST, tparm, 1, NULL);
	t_showtime = now();
	t_snr_req = now() + SNR_FIRST - SNR_AGAIN;
	us_retry = 1;
	n_showtime++;
	led("on");
	say(LOG_NOTICE, "line is up (%u)", n_showtime);
}

static void showtime_leave(void)
{
	static const unsigned short end[2] = { 0, 0 };

	dp_showtime(0);
	us_forget();
	/* the counterpart of what was sent when showtime began */
	msg_send(MSG_SHOWTIME_START, end, 2, NULL);
	led("blink");
	if (n_fail_words >= 2)
		say(LOG_NOTICE, "line is down after %ld s, fail reason %04X %04X %04X %04X",
		    (long)(now() - t_showtime), fail_words[0], fail_words[1],
		    n_fail_words > 2 ? fail_words[2] : 0, n_fail_words > 3 ? fail_words[3] : 0);
	else
		say(LOG_NOTICE, "line is down after %ld s", (long)(now() - t_showtime));
}

/*
 * The datapath can stop moving packets while the line stays in showtime:
 * the driver then logs "tx stall" and restarts the chip's datapath firmware,
 * which was seen not to help. Two signs are watched here: the driver's own
 * stall counter, and packets being sent for a while with none received
 * although some had been received before.
 *
 * Step 1 tells the datapath "no showtime" and "showtime" again, which costs
 * nothing. Step 2 ends the daemon so that it is started afresh with newly
 * loaded drivers: the one cure that is known to work, at the price of a new
 * training of the line. Because every training is seen by the provider,
 * there are at most MAX_RESTARTS of them in RESTART_WINDOW seconds.
 *
 * Returns 0, or -1 when the daemon has to end for a restart.
 */
#define MAX_RESTARTS	3
#define RESTART_WINDOW	(6 * 3600)
#define RESTART_PAUSE	3600

/* Notes this restart; false if there were too many already. */
static int restart_allowed(void)
{
	char path[256];
	long t, nowt = (long)now(), keep[MAX_RESTARTS + 1];
	int n = 0, i;
	FILE *f;

	snprintf(path, sizeof(path), "%s.restarts", status_path);
	f = fopen(path, "r");
	if (f) {
		while (n < MAX_RESTARTS && fscanf(f, "%ld", &t) == 1)
			if (nowt - t < RESTART_WINDOW && t <= nowt)
				keep[n++] = t;
		fclose(f);
	}
	if (n >= MAX_RESTARTS)
		return 0;
	keep[n++] = nowt;
	f = fopen(path, "w");
	if (f) {
		for (i = 0; i < n; i++)
			fprintf(f, "%ld\n", keep[i]);
		fclose(f);
	}
	return 1;
}

static struct {
	long stalls;			/* driver counter when showtime began */
	unsigned long long rx, tx, rx0;	/* last seen, and at showtime */
	double rx_moved, acted;
	int step;
} sw;

static void stall_reset(void)
{
	sw.stalls = dp_stalls();
	sw.rx = sw.rx0 = net_stat("rx_packets");
	sw.tx = net_stat("tx_packets");
	sw.rx_moved = now();
	sw.acted = 0;
	sw.step = 0;
}

static int stall_check(void)
{
	unsigned long long rx = net_stat("rx_packets"), tx = net_stat("tx_packets");
	long stalls = dp_stalls();
	int stalled;

	if (rx != sw.rx) {
		if (sw.step && rx - sw.rx >= 3) {
			say(LOG_NOTICE, "datapath moves again after step %d", sw.step);
			sw.step = 0;
			sw.stalls = stalls;
		}
		sw.rx = rx;
		sw.tx = tx;
		sw.rx_moved = now();
	}
	stalled = (stalls >= 0 && sw.stalls >= 0 && stalls > sw.stalls) ||
		  (sw.rx - sw.rx0 >= 10 && tx - sw.tx >= 5 && now() - sw.rx_moved >= 45);
	if (!stalled || now() - sw.acted < 25)
		return 0;

	sw.acted = now();
	sw.stalls = stalls;
	sw.rx_moved = now();
	sw.tx = tx;
	sw.step++;
	if (sw.step == 1) {
		n_stall++;
		say(LOG_ERR, "datapath stalled in showtime (driver counts %ld stalls, "
		    "rx %llu tx %llu): step 1, showtime off and on", stalls, rx, tx);
		dp_showtime(0);
		sleep(1);
		dp_showtime(1);
	} else if (restart_allowed()) {
		say(LOG_ERR, "datapath still stalled: step 2, restarting everything");
		return -1;
	} else {
		say(LOG_ERR, "datapath still stalled, but %d restarts in the last %d h: "
		    "waiting %d min before the next one", MAX_RESTARTS, RESTART_WINDOW / 3600,
		    RESTART_PAUSE / 60);
		sw.acted = now() + RESTART_PAUSE - 25;
		sw.step = 1;
	}
	return 0;
}

static void on_sig(int s)
{
	if (s == SIGUSR1)
		resync = 1;
	else
		stop = 1;
}

static int have_file(const char *p)
{
	struct stat st;

	return stat(p, &st) == 0 && st.st_size > 0;
}

int main(int argc, char **argv)
{
	double t_status = 0, t_poll = 0, t_ready = 0, t_stall = 0;
	int c, was_up = 0, rc = 1;
	char dir[256], *slash;

	while ((c = getopt(argc, argv, "d:s:l:n:i:v")) != -1) {
		if (c == 'd')
			dev_path = optarg;
		else if (c == 's')
			status_path = optarg;
		else if (c == 'l')
			led_path = optarg;
		else if (c == 'n')
			netdev = optarg;
		else if (c == 'i')
			interval = atoi(optarg) > 0 ? atoi(optarg) : 5;
		else if (c == 'v')
			verbose = 1;
		else
			return 2;
	}
	openlog("vrx618d", LOG_PID | LOG_PERROR, LOG_DAEMON);
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGUSR1, on_sig);
	signal(SIGPIPE, SIG_IGN);

	snprintf(dir, sizeof(dir), "%s", status_path);
	slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		mkdir(dir, 0755);
	}
	led("off");

	if (!have_file(FW_DIR "/xcpe_fw.bin") || !have_file(FW_DIR "/aca_fw.bin")) {
		say(LOG_ERR, "firmware missing: " FW_DIR "/xcpe_fw.bin and aca_fw.bin have to be "
		    "taken from a vendor's firmware image");
		write_status();
		return 3;
	}
	read_fw_version();

	fd_cmd = open(dev_path, O_RDWR);
	if (fd_cmd < 0) {
		say(LOG_ERR, "%s: %s (drivers loaded?)", dev_path, strerror(errno));
		return 1;
	}
	say(LOG_INFO, "starting, firmware %s", fw_version[0] ? fw_version : "of unknown version");
	led("blink");

	if (driver_init() < 0 || wait_state(ST_RESET, 20) < 0)
		goto out;
	{
		static const unsigned short zero[1] = { 0 };

		if (msg_send(MSG_OPERATOR_CONFIG, zero, 1, NULL) < 0)
			goto out;
	}
	if (send_table("boot", vrx618_boot, sizeof(vrx618_boot) / sizeof(vrx618_boot[0])) < 0 ||
	    state_set(ST_READY) < 0 || wait_state(ST_READY, 15) < 0)
		goto out;

	/* The datapath driver registers with the PMI driver when it is loaded. */
	if (system("modprobe dsl_gfast_drv_dp") != 0) {
		say(LOG_ERR, "loading the datapath driver failed");
		goto out;
	}
	sleep(1);
	if (dp_state_set(PMI_DP_ACC_DEV_CFG_STATE_DEV_RUN, PMI_DP_ACC_DEV_CFG_TC_MODE_PTM) < 0)
		goto out;
	if (send_table("init", vrx618_init, sizeof(vrx618_init) / sizeof(vrx618_init[0])) < 0)
		goto out;
	if (activate() < 0)
		goto out;
	write_status();

	while (!stop) {
		int up;

		drain_events(250);
		if (stop)
			break;
		if (now() - t_poll >= 1) {
			t_poll = now();
			if (state_get() < 0) {
				say(LOG_ERR, "the firmware does not answer any more");
				goto out;
			}
		}
		up = !!(state & ST_SHOWTIME);
		if (up && !was_up) {
			showtime_enter();
			stall_reset();
			t_status = 0;
		} else if (!up && was_up) {
			showtime_leave();
			t_status = 0;
		}
		was_up = up;
		/* The SNR of the upstream is not there when the line comes up,
		 * and it changes: ask for it after a while and now and then.
		 */
		if (up && now() - t_snr_req >= ((us_have & 4) ? SNR_AGAIN : SNR_FIRST)) {
			static const unsigned short snr[1] = { 0x0004 };

			t_snr_req = now();
			msg_send(MSG_TEST_PARAMS_REQUEST, snr, 1, NULL);
		}
		/* HLOG and QLN come once, right after the line came up. The
		 * vendor's daemon asks again after some seconds; so does this
		 * one if they have not arrived.
		 */
		if (up && us_retry && now() - t_showtime >= 12) {
			static const unsigned short hq[1] = { 0x0003 };

			us_retry = 0;
			if ((us_have & 3) != 3) {
				say(LOG_INFO, "upstream HLOG/QLN not complete (%X), asking again", us_have);
				msg_send(MSG_TEST_PARAMS_REQUEST, hq, 1, NULL);
			}
		}
		if (up && now() - t_stall >= 5) {
			t_stall = now();
			if (stall_check() < 0)
				goto out;
		}

		if (state & (ST_BOOT | ST_RESET)) {
			/* the firmware has started again: everything from the beginning */
			say(LOG_ERR, "the firmware has restarted (state %05X)", state);
			goto out;
		}
		if (resync) {
			resync = 0;
			if (!(state & ST_READY)) {
				say(LOG_NOTICE, "resync requested");
				state_set(ST_READY);
			}
		}
		/*
		 * The firmware retries the handshake on its own. Only when it has
		 * given up and sits in "ready" does it need a new activation.
		 */
		if (state & ST_READY) {
			if (!t_ready)
				t_ready = now();
			else if (now() - t_ready >= 2) {
				t_ready = 0;
				if (activate() < 0)
					goto out;
			}
		} else {
			t_ready = 0;
		}
		if (now() - t_status >= (up ? interval : 2)) {
			t_status = now();
			write_status();
		}
	}
	rc = 0;
out:
	if (was_up || (state != ST_NONE && (state & ST_SHOWTIME)))
		dp_showtime(0);
	if (fd_cmd >= 0 && state != ST_NONE && !(state & (ST_BOOT | ST_RESET)))
		state_set(ST_READY);	/* take the line down */
	state = ST_NONE;
	write_status();
	led("off");
	say(LOG_INFO, "stopped%s", rc ? " after an error" : "");
	if (fd_evt >= 0)
		close(fd_evt);
	if (fd_cmd >= 0)
		close(fd_cmd);
	closelog();
	return rc;
}
