// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO CKB01 SDX55 SysDaemon supervision over MHI IP_SW0.
 * Independent C implementation of the OEM Thrift heartbeat framing
 * documented for the SoftBank Air Terminal 5 (OPPO CKB01).
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define IFACE "mhi_swip0"
#define PORT 19888
#define MAX_CLIENTS 4
#define SERVER_TIMEOUT_MS 2000
#define MAX_REQ_LEN 1024

/*
 * 44-byte Thrift framing header + 160-byte JSON body + trailing NUL
 * (205 bytes total, sent via sizeof(req)).
 */
static const char req[] =
	"\x80\x01\x00\x01\x00\x00\x00\x19"
	"message:MsgSendAndRecieve"
	"\x00\x00\x00\x00\x0b\x00\x01\x00\x00\x00\xa0"

	"{\n\t\"ApiName\" : \"HeartBeatSignal\",\n\t\"RequestBody\" : "
	"\"{\\n\\t\\\"ServProcName\\\" : \\\"service_daemon\\\",\\n\\t\\\"SessionId\\\" : 424242\\n}\\n\",\n"
	"\t\"ServiceName\" : \"SysDaemon\"\n}\n";

/*
 * 36-byte Thrift framing header + 70-byte JSON body + trailing NUL
 * (107 bytes total).
 */
static const char reply[] =
	"\x80\x01\x00\x02\x00\x00\x00\x11"
	"MsgSendAndRecieve"
	"\x00\x00\x00\x00\x0b\x00\x00\x00\x00\x00\x46"
	"{\n\t\"ErrorCode\" : 0,\n\t\"ResponseBody\" : "
	"\"{\\n\\t\\\"ErrorCode\\\" : 0\\n}\\n\"\n}\n"
	"\x00";

#define REPLY_LEN	(sizeof(reply) - 1)

struct client_slot {
	int fd;
	uint8_t rxbuf[MAX_REQ_LEN];
	size_t rxlen;
	size_t sent;
	bool got_req;
	int64_t deadline_ms;
};

static struct sockaddr_in local, peer;

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return 0;

	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void close_slot(struct client_slot *slot)
{
	if (slot->fd >= 0) {
		close(slot->fd);
		slot->fd = -1;
	}
	slot->rxlen = 0;
	slot->sent = 0;
	slot->got_req = false;
	slot->deadline_ms = 0;
}

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/*
 * Check whether buf[0..len) contains a complete Thrift binary CALL frame.
 * Returns 1 if complete, 0 if more bytes are needed, -1 if malformed.
 */
static int thrift_call_complete(const uint8_t *buf, size_t len)
{
	uint32_t hdr, name_len;
	size_t pos;

	if (len < 12)
		return 0;

	hdr = read_be32(buf);
	if ((hdr & 0xffff0000U) != 0x80010000U)
		return -1;

	name_len = read_be32(buf + 4);
	if (name_len > 256)
		return -1;

	pos = 8 + (size_t)name_len + 4;
	if (len <= pos)
		return 0;

	while (pos < len) {
		uint8_t ftype = buf[pos++];
		uint32_t flen;

		if (ftype == 0)
			return 1;
		if (len - pos < 2)
			return 0;
		pos += 2;

		switch (ftype) {
		case 2: /* T_BOOL */
		case 3: /* T_BYTE */
			flen = 1;
			break;
		case 6: /* T_I16 */
			flen = 2;
			break;
		case 8: /* T_I32 */
			flen = 4;
			break;
		case 4: /* T_DOUBLE */
		case 10: /* T_I64 */
			flen = 8;
			break;
		case 11: /* T_STRING */
			if (len - pos < 4)
				return 0;
			flen = read_be32(buf + pos);
			pos += 4;
			if (flen > MAX_REQ_LEN)
				return -1;
			break;
		default:
			return -1;
		}

		if (len - pos < flen)
			return 0;
		pos += flen;
	}

	return 0;
}

static bool send_all(int fd, const char *buf, size_t len)
{
	while (len) {
		ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		buf += n;
		len -= (size_t)n;
	}

	return true;
}

static bool recv_all(int fd, char *buf, size_t len)
{
	while (len) {
		ssize_t n = recv(fd, buf, len, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		buf += n;
		len -= (size_t)n;
	}

	return true;
}

static bool client_exchange(int fd)
{
	struct timeval timeout = { .tv_sec = 3 };
	char buf[REPLY_LEN];
	int ret;

	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
	    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)))
		return false;

	/* Never fall through to the WAN while IP_SW0 is missing. */
	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, IFACE, sizeof(IFACE)))
		return false;

	do {
		ret = connect(fd, (struct sockaddr *)&peer, sizeof(peer));
	} while (ret < 0 && errno == EINTR);
	if (ret < 0)
		return false;

	if (!send_all(fd, req, sizeof(req)))
		return false;

	return recv_all(fd, buf, REPLY_LEN) && !memcmp(buf, reply, REPLY_LEN);
}

static void server_flush_reply(struct client_slot *slot)
{
	while (slot->sent < REPLY_LEN) {
		ssize_t n = send(slot->fd, reply + slot->sent,
				 REPLY_LEN - slot->sent, MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return;
			close_slot(slot);
			return;
		}
		if (n == 0) {
			close_slot(slot);
			return;
		}
		slot->sent += (size_t)n;
	}

	close_slot(slot);
}

static int server(void)
{
	struct client_slot slots[MAX_CLIENTS];
	int fd, one = 1, i;

	for (i = 0; i < MAX_CLIENTS; i++) {
		slots[i].fd = -1;
		slots[i].rxlen = 0;
		slots[i].sent = 0;
		slots[i].got_req = false;
		slots[i].deadline_ms = 0;
	}

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 1;
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) ||
	    bind(fd, (struct sockaddr *)&local, sizeof(local)) ||
	    listen(fd, 8)) {
		syslog(LOG_ERR, "Cannot listen: %m");
		close(fd);
		return 1;
	}

	for (;;) {
		struct pollfd pfds[1 + MAX_CLIENTS];
		int slot_map[MAX_CLIENTS];
		nfds_t nfds = 1;
		int64_t now = monotonic_ms();
		int timeout_ms = -1;
		int ret;

		pfds[0].fd = fd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;

		for (i = 0; i < MAX_CLIENTS; i++) {
			int64_t rem;

			if (slots[i].fd < 0)
				continue;
			rem = slots[i].deadline_ms - now;
			if (rem <= 0) {
				close_slot(&slots[i]);
				continue;
			}
			if (timeout_ms < 0 || rem < timeout_ms)
				timeout_ms = (int)rem;
			pfds[nfds].fd = slots[i].fd;
			pfds[nfds].events = slots[i].got_req ? POLLOUT : POLLIN;
			pfds[nfds].revents = 0;
			slot_map[nfds - 1] = i;
			nfds++;
		}

		ret = poll(pfds, nfds, timeout_ms);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			syslog(LOG_ERR, "poll failed: %m");
			break;
		}

		now = monotonic_ms();

		for (nfds_t p = 1; p < nfds; p++) {
			struct client_slot *slot = &slots[slot_map[p - 1]];
			short revents = pfds[p].revents;

			if (slot->fd < 0)
				continue;
			if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
				close_slot(slot);
				continue;
			}
			if (!slot->got_req && (revents & POLLIN)) {
				ssize_t n;
				int complete;

				do {
					n = recv(slot->fd, slot->rxbuf + slot->rxlen,
						 sizeof(slot->rxbuf) - slot->rxlen, 0);
				} while (n < 0 && errno == EINTR);

				if (n > 0) {
					slot->rxlen += (size_t)n;
					complete = thrift_call_complete(slot->rxbuf,
									slot->rxlen);
					if (complete > 0) {
						slot->got_req = true;
						server_flush_reply(slot);
					} else if (complete < 0 ||
						   slot->rxlen == sizeof(slot->rxbuf)) {
						close_slot(slot);
					}
				} else if (n == 0 ||
					   (errno != EAGAIN && errno != EWOULDBLOCK)) {
					close_slot(slot);
				}
				continue;
			}
			if (slot->got_req && (revents & POLLOUT))
				server_flush_reply(slot);
		}

		if (pfds[0].revents & POLLIN) {
			for (;;) {
				struct sockaddr_in from;
				socklen_t len = sizeof(from);
				int conn, target = -1;

				conn = accept4(fd, (struct sockaddr *)&from, &len,
					       SOCK_NONBLOCK | SOCK_CLOEXEC);
				if (conn < 0) {
					if (errno == EINTR)
						continue;
					break;
				}
				if (from.sin_addr.s_addr != peer.sin_addr.s_addr) {
					close(conn);
					continue;
				}
				for (i = 0; i < MAX_CLIENTS; i++) {
					if (slots[i].fd < 0) {
						target = i;
						break;
					}
					if (target < 0 ||
					    slots[i].deadline_ms < slots[target].deadline_ms)
						target = i;
				}
				close_slot(&slots[target]);
				slots[target].fd = conn;
				slots[target].deadline_ms = now + SERVER_TIMEOUT_MS;
			}
		}
	}

	for (i = 0; i < MAX_CLIENTS; i++)
		close_slot(&slots[i]);
	close(fd);
	return 1;
}

int main(int argc, char **argv)
{
	bool ok, online = false;
	int fd;

	if (argc != 2)
		return 2;
	openlog("ckb01-heartbeat", LOG_PID, LOG_DAEMON);
	local.sin_family = peer.sin_family = AF_INET;
	local.sin_port = peer.sin_port = htons(PORT);
	inet_pton(AF_INET, "169.254.10.1", &local.sin_addr);
	inet_pton(AF_INET, "169.254.10.2", &peer.sin_addr);

	if (!strcmp(argv[1], "listen"))
		return server();
	if (strcmp(argv[1], "send"))
		return 2;

	for (;;) {
		fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		ok = fd >= 0 && client_exchange(fd);
		if (fd >= 0)
			close(fd);
		if (online != ok) {
			online = ok;
			syslog(ok ? LOG_INFO : LOG_WARNING, "SDX55 heartbeat %s",
			       ok ? "confirmed" : "lost");
		}
		sleep(ok ? 9 : 2);
	}
}
