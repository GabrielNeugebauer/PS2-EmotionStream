#include "session.h"

#include <stdio.h>
#include <string.h>

#ifdef _EE
#include <ps2ip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "sha256.h"
#ifdef _EE
#include "net.h"
#endif

#define MAX_BURST 32 /* packets handled per session_pump() call */

static struct session *volatile s_direct; /* for session_direct(), while streaming */

#define barrier() __asm__ __volatile__("" ::: "memory")

static void header(struct pm_header *h, int type)
{
	h->magic[0] = 'P';
	h->magic[1] = 'M';
	h->version = PM_VERSION;
	h->type = type;
}

static void send_to(int sock, uint32_t ip, const void *msg, int len)
{
	struct sockaddr_in to;

	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(PM_PORT);
	to.sin_addr.s_addr = ip;
	sendto(sock, msg, len, 0, (struct sockaddr *)&to, sizeof(to));
}

/* The next packet, or -1. Waits up to `wait_ms` for one. It is good until the
   next call. */
#ifdef _EE
static int receive_any(int sock, const uint8_t **data, uint32_t *ip, uint16_t *port, int wait_ms)
{
	(void)sock; /* net.c reads it */
	return net_receive(data, ip, port, wait_ms);
}
#else
static void net_flush(void)
{
}

static int receive_any(int sock, const uint8_t **data, uint32_t *ip, uint16_t *port, int wait_ms)
{
	static uint8_t buf[PM_MAX_PACKET] __attribute__((aligned(16)));
	struct timeval tv = {wait_ms / 1000, (wait_ms % 1000) * 1000};
	struct sockaddr_in from;
	socklen_t fromlen = sizeof(from);
	fd_set fds;
	int n;

	FD_ZERO(&fds);
	FD_SET(sock, &fds);
	if (select(sock + 1, &fds, NULL, NULL, &tv) <= 0)
		return -1;
	n = recvfrom(sock, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
	*data = buf;
	*ip = from.sin_addr.s_addr;
	*port = from.sin_port;
	return n;
}
#endif

/* Returns the length of a valid message, 0 for one to ignore, -1 for none. */
static int receive(int sock, const uint8_t **data, uint32_t *from_ip, int wait_ms)
{
	const struct pm_header *h;
	uint16_t port;
	int n = receive_any(sock, data, from_ip, &port, wait_ms);

	if (n < 0)
		return -1;
	h = (const void *)*data;
	if (n < (int)sizeof(*h) || h->magic[0] != 'P' || h->magic[1] != 'M' ||
	    h->version != PM_VERSION || port != htons(PM_PORT))
		return 0;
	return n;
}

/* Waits up to 50 ms for a message of this type, from `ip` if that is not 0.
   Everything else is skipped: the picture may already be arriving. */
static int expect(int sock, void *buf, int size, int type, int len, uint32_t ip, uint32_t *from_ip)
{
	uint32_t start = plat_ms(), passed;
	const uint8_t *data;

	while ((passed = plat_ms() - start) < 50) {
		int n = receive(sock, &data, from_ip, 50 - passed);
		if (n >= len && ((const struct pm_header *)data)->type == type && (!ip || *from_ip == ip)) {
			memcpy(buf, data, n < size ? n : size);
			return 1;
		}
	}
	return 0;
}

int session_socket(void)
{
	int yes = 1;
	int sock = socket(AF_INET, SOCK_DGRAM, 0);

	if (sock >= 0)
		setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
	return sock;
}

int session_discover(int sock, struct host *hosts, int max, uint32_t ms)
{
	union { struct pm_announce a; uint8_t raw[PM_MAX_PACKET]; } buf;
	struct pm_header ask;
	uint32_t start = plat_ms(), asked = 0, ip;
	int count = 0, i;

	net_flush();
	header(&ask, PM_DISCOVER);
	while (plat_ms() - start < ms) {
		if (!asked || plat_ms() - asked > 400) {
			asked = stamp(plat_ms());
			send_to(sock, 0xffffffff, &ask, sizeof(ask));
		}
		if (!expect(sock, &buf, sizeof(buf), PM_ANNOUNCE, sizeof(buf.a), 0, &ip))
			continue;
		for (i = 0; i < count && hosts[i].ip != ip; i++)
			;
		if (i < count || count == max)
			continue;
		hosts[count].ip = ip;
		memcpy(hosts[count].name, buf.a.name, PM_NAME_LEN);
		hosts[count].name[PM_NAME_LEN - 1] = 0;
		count++;
	}
	return count;
}

uint32_t session_pin(const uint8_t key[16])
{
	struct sha256 s;
	uint8_t d[32];

	sha256_init(&s);
	sha256_add(&s, "pin", 3);
	sha256_add(&s, key, 16);
	sha256_end(&s, d);
	return (d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24) % 1000000;
}

static void client_id(const uint8_t key[16], uint8_t id[8])
{
	struct sha256 s;
	uint8_t d[32];

	sha256_init(&s);
	sha256_add(&s, key, 16);
	sha256_end(&s, d);
	memcpy(id, d, 8);
}

int session_pair(int sock, uint32_t ip, const uint8_t key[16], const char *name, wait_fn wait, void *arg)
{
	union { struct pm_pair_result r; uint8_t raw[PM_MAX_PACKET]; } buf;
	struct pm_pair msg;
	uint32_t sent = 0, heard = plat_ms(), from;

	memset(&msg, 0, sizeof(msg));
	net_flush();
	header(&msg.h, PM_PAIR);
	memcpy(msg.key, key, 16);
	snprintf(msg.name, sizeof(msg.name), "%s", name);
	for (;;) {
		if (wait && wait(arg))
			return SESSION_CANCELLED;
		if (plat_ms() - heard > 5000)
			return SESSION_TIMEOUT;
		if (!sent || plat_ms() - sent > 500) {
			sent = stamp(plat_ms());
			send_to(sock, ip, &msg, sizeof(msg));
		}
		if (!expect(sock, &buf, sizeof(buf), PM_PAIR_RESULT, sizeof(buf.r), ip, &from))
			continue;
		heard = plat_ms();
		if (buf.r.status == PM_PAIR_OK)
			return SESSION_OK;
		if (buf.r.status == PM_PAIR_DENIED)
			return SESSION_FAILED;
	}
}

int session_hello(int sock, uint32_t ip, const uint8_t key[16], struct pm_challenge *reply, wait_fn wait, void *arg)
{
	union { struct pm_challenge c; uint8_t raw[PM_MAX_PACKET]; } buf;
	struct pm_hello msg;
	uint32_t start = plat_ms(), sent = 0, from;

	net_flush();
	header(&msg.h, PM_HELLO);
	client_id(key, msg.client_id);
	plat_random(msg.client_nonce, sizeof(msg.client_nonce));
	while (plat_ms() - start < 3000) {
		if (wait && wait(arg))
			return SESSION_CANCELLED;
		if (!sent || plat_ms() - sent > 300) {
			sent = stamp(plat_ms());
			send_to(sock, ip, &msg, sizeof(msg));
		}
		if (!expect(sock, &buf, sizeof(buf), PM_CHALLENGE, sizeof(buf.c), ip, &from) ||
		    memcmp(buf.c.client_nonce, msg.client_nonce, 16))
			continue;
		*reply = buf.c;
		if (reply->napps > PM_MAX_APPS)
			reply->napps = PM_MAX_APPS;
		return reply->status;
	}
	return SESSION_TIMEOUT;
}

int session_start(struct session *s, int sock, uint32_t ip, const uint8_t key[16],
		  const struct pm_challenge *challenge, const struct stream_config *cfg,
		  uint8_t *rx_memory, wait_fn wait, void *arg)
{
	union { struct pm_started r; uint8_t raw[PM_MAX_PACKET]; } buf;
	struct pm_start msg;
	uint8_t mac[32];
	uint32_t start = plat_ms(), sent = 0, from;

	s_direct = NULL;
	memset(&msg, 0, sizeof(msg));
	net_flush();
	header(&msg.h, PM_START);
	client_id(key, msg.client_id);
	memcpy(msg.client_nonce, challenge->client_nonce, 16);
	msg.width = cfg->width;
	msg.height = cfg->height;
	msg.kbps = cfg->kbps;
	msg.fps = cfg->fps;
	msg.app = cfg->app;
	msg.audio = cfg->audio;
	msg.wide = cfg->wide;
	msg.flags = cfg->flags;
	hmac_sha256(key, 16, challenge->host_nonce, 16, &msg, sizeof(msg) - sizeof(msg.mac), mac);
	memcpy(msg.mac, mac, sizeof(msg.mac));

	/* The host may put up a screen-sharing prompt, so be patient. */
	while (plat_ms() - start < 60000) {
		if (wait && wait(arg))
			return SESSION_CANCELLED;
		if (!sent || plat_ms() - sent > 500) {
			sent = stamp(plat_ms());
			send_to(sock, ip, &msg, sizeof(msg));
		}
		if (!expect(sock, &buf, sizeof(buf), PM_STARTED, sizeof(buf.r), ip, &from) ||
		    memcmp(buf.r.client_nonce, msg.client_nonce, 16))
			continue;
		if (buf.r.status != PM_OK)
			return buf.r.status;

		memset(s, 0, sizeof(*s));
		s->sock = sock;
		s->ip = ip;
		s->id = buf.r.session;
		s->last_packet_ms = plat_ms();
		hmac_sha256(key, 16, challenge->host_nonce, 16, msg.client_nonce, 16, s->key);
		rx_init(&s->rx, rx_memory);
		s_direct = s;
		return SESSION_OK;
	}
	return SESSION_TIMEOUT;
}

/* The sum of four 16-bit numbers. */
static inline uint32_t sum4(uint64_t x)
{
	return (x & 0xffff) + (x >> 16 & 0xffff) + (x >> 32 & 0xffff) + (uint32_t)(x >> 48);
}

/* Adler-32, as in zlib. Every byte of the stream goes through here, so it takes
   eight at a time (little endian): the even and the odd ones are added up as four
   16-bit numbers each, which cannot overflow within 22 rounds. */
static uint32_t adler32(uint32_t sum, const uint8_t *p, uint32_t len)
{
	const uint64_t mask = 0x00ff00ff00ff00ffull;
	uint32_t a = sum & 0xffff, b = sum >> 16;

	while (len) {
		uint32_t n = len > 5552 ? 5552 : len; /* no overflow before the modulo */
		len -= n;
		for (; n && (uintptr_t)p % 8; n--) {
			a += *p++;
			b += a;
		}
		while (n >= 8) {
			uint32_t rounds = n / 8 > 22 ? 22 : n / 8, i;
			uint64_t even = 0, odd = 0, before_even = 0, before_odd = 0;

			for (i = 0; i < rounds; i++, p += 8) {
				uint64_t x;
				if (i % 8 == 0)
					__builtin_prefetch(p + 64);
				memcpy(&x, __builtin_assume_aligned(p, 8), 8);
				before_even += even;
				before_odd += odd;
				even += x & mask;
				odd += x >> 8 & mask;
			}
			b += rounds * 8 * a + 8 * (sum4(before_even) + sum4(before_odd));
			/* within eight bytes, the first counts eight times and so on */
			b += 8 * (even & 0xffff) + 6 * (even >> 16 & 0xffff) + 4 * (even >> 32 & 0xffff) + 2 * (even >> 48);
			b += 7 * (odd & 0xffff) + 5 * (odd >> 16 & 0xffff) + 3 * (odd >> 32 & 0xffff) + (odd >> 48);
			a += sum4(even) + sum4(odd);
			n -= rounds * 8;
		}
		while (n--) {
			a += *p++;
			b += a;
		}
		a %= 65521;
		b %= 65521;
	}
	return b << 16 | a;
}

/* Sign and send a message whose last PM_MAC_LEN bytes are the MAC. */
static void send_signed(struct session *s, void *msg, int len)
{
	uint8_t mac[32];

	hmac_sha256(s->key, 32, msg, len - PM_MAC_LEN, NULL, 0, mac);
	memcpy((uint8_t *)msg + len - PM_MAC_LEN, mac, PM_MAC_LEN);
	send_to(s->sock, s->ip, msg, len);
}

/* Returns how many pictures became ready, or -1 if another thread is in here. That
   one runs on when this returns, so waiting for it would be for ever. */
static int take_video(struct session *s, const uint8_t *buf, uint32_t n)
{
	struct pm_video head;
	uint32_t len = n - sizeof(head);
	int ready;

	if (n <= sizeof(head))
		return 0;
	memcpy(&head, buf, sizeof(head)); /* may not be aligned */
	if (head.session != s->id || adler32(adler32(1, (const uint8_t *)&head, sizeof(head) - 4), buf + sizeof(head), len) != head.sum)
		return 0;
	if (s->rx_busy)
		return -1;
	s->rx_busy = 1;
	barrier();
	memcpy((void *)s->rumble, head.rumble, 4);
	s->aspect = head.aspect;
	ready = rx_video(&s->rx, &head, buf + sizeof(head), len, plat_ms());
	barrier();
	s->rx_busy = 0;
	return ready;
}

int session_direct(const uint8_t *data, uint32_t len, uint32_t ip, uint16_t port)
{
	struct session *s = s_direct;
	const struct pm_header *h = (const void *)data; /* only bytes in there */
	struct pm_video head;
	int ready;

	if (!s || ip != s->ip || port != htons(PM_PORT) || len <= sizeof(head) || h->magic[0] != 'P' || h->magic[1] != 'M' ||
	    h->version != PM_VERSION || h->type != PM_VIDEO)
		return SESSION_NOT_DIRECT;
	ready = take_video(s, data, len);
	if (ready < 0)
		return SESSION_NOT_DIRECT;
	s->last_packet_ms = plat_ms();
	s->packets++;
	s->bytes += len;
	if (ready) {
		plat_ready();
		return SESSION_TAKEN;
	}
	memcpy(&head, data, sizeof(head));
	return head.frag + 1 >= head.nfrags ? SESSION_INCOMPLETE : SESSION_TAKEN;
}

static int handle(struct session *s, const uint8_t *buf, int n)
{
	const struct pm_header *h = (const void *)buf;

	if (h->type == PM_VIDEO)
		return take_video(s, buf, n) > 0;
	if (h->type == PM_AUDIO && n > (int)sizeof(struct pm_audio)) {
		const struct pm_audio *a = (const void *)buf;

		if (a->session != s->id || (int32_t)(a->seq - s->audio_seq) < 0 ||
		    adler32(adler32(1, buf, sizeof(*a) - 4), buf + sizeof(*a), n - sizeof(*a)) != a->sum)
			return 0;
		s->audio_seq = a->seq + 1;
		plat_audio(buf + sizeof(*a), n - sizeof(*a));
		return 0;
	}
	if (h->type == PM_STATUS && n >= (int)sizeof(struct pm_status)) {
		const struct pm_status *t = (const void *)buf;

		if (t->session == s->id && (int32_t)(t->seq - s->status.seq) > 0 &&
		    s->input_seq - t->seq < 64) {
			s->status = *t;
			s->status_ms = stamp(plat_ms());
			s->rtt_ms = plat_ms() - s->input_ms[t->seq % 128];
		}
		return 0;
	}
	if (h->type == PM_END && n >= (int)sizeof(struct pm_end) && ((const struct pm_end *)buf)->session == s->id)
		s->ended = 1;
	return 0;
}

int session_pump(struct session *s, int wait_ms)
{
	const uint8_t *buf;
	struct pm_nack nack;
	uint32_t from;
	int i, n, ready = 0;

	for (i = 0; i < MAX_BURST; i++) {
		n = receive(s->sock, &buf, &from, i ? 0 : wait_ms);
		if (n < 0)
			break;
		if (!n || from != s->ip)
			continue;
		s->last_packet_ms = plat_ms();
		s->packets++;
		s->bytes += n;
		ready += handle(s, buf, n);
	}
	if (s->rx_busy) /* soon enough next time */
		return ready;
	s->rx_busy = 1;
	barrier();
	n = rx_poll(&s->rx, &nack, plat_ms());
	barrier();
	s->rx_busy = 0;
	if (n) {
		header(&nack.h, PM_NACK);
		nack.session = s->id;
		nack.seq = ++s->nack_seq;
		memset(nack.reserved, 0, sizeof(nack.reserved));
		send_signed(s, &nack, sizeof(nack));
	}
	return ready;
}

void session_input(struct session *s, const struct pm_pad pad[2], uint32_t decode_us)
{
	struct pm_input msg;

	header(&msg.h, PM_INPUT);
	msg.session = s->id;
	msg.seq = ++s->input_seq;
	memcpy(msg.pad, pad, sizeof(msg.pad));
	s->input_ms[msg.seq % 128] = plat_ms();
	msg.decode_us = decode_us;
	msg.frames_lost = s->rx.lost;
	send_signed(s, &msg, sizeof(msg));
}

void session_report(struct session *s, const char *text)
{
	static uint32_t seq;
	struct pm_report msg;
	int i;

	memset(&msg, 0, sizeof(msg));
	header(&msg.h, PM_REPORT);
	msg.session = s->id;
	msg.seq = ++seq;
	snprintf(msg.text, sizeof(msg.text), "%s", text);
	for (i = 0; i < 3; i++)
		send_signed(s, &msg, sizeof(msg));
}

void session_stop(struct session *s)
{
	struct pm_stop msg;
	int i;

	s_direct = NULL;
	/* Repeated because it is not acknowledged; the host also times out. */
	for (i = 0; i < 3; i++) {
		header(&msg.h, PM_STOP);
		msg.session = s->id;
		msg.seq = ++s->input_seq;
		send_signed(s, &msg, sizeof(msg));
	}
}
