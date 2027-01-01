/* The whole application against a fake host living behind the socket calls, for
   emulators without a network. Links the normal objects with --wrap; buttons
   are pressed automatically. Drops some packets so that retransmission runs. */
#include <delaythread.h>
#include <kernel.h>
#include <libpad.h>
#include <ps2ip.h>
#include <stdio.h>
#include <string.h>

#include "../src/pad.h"
#include "../src/save.h"
#include "../src/session.h"

extern unsigned char clip[];
extern unsigned int size_clip;

#define HOST_IP (10 | 5u << 24)
#define STREAM_FRAMES 330

static u8 s_reply[PM_MAX_PACKET];
static int s_reply_len;
static int s_fps = 30;
static int s_test; /* streaming for the speed test */
static struct pm_input s_last;
static int s_paired, s_streaming, s_hellos;
static u32 s_stream_start, s_frame, s_frag, s_pos, s_first_pos, s_sent, s_resent, s_nacks, s_inputs;
static struct { u32 frame, pos; } s_history[16];
static struct pm_nack s_nack;
static int s_nack_next = PM_MAX_FRAGS;
static u32 s_audio_seq;

static void head(struct pm_header *h, int type)
{
	h->magic[0] = 'P';
	h->magic[1] = 'M';
	h->version = PM_VERSION;
	h->type = type;
}

static u32 adler(const u8 *a, u32 alen, const u8 *b, u32 blen)
{
	u32 x = 1, y = 0, i;

	for (i = 0; i < alen + blen; i++) {
		x = (x + (i < alen ? a[i] : b[i - alen])) % 65521;
		y = (y + x) % 65521;
	}
	return y << 16 | x;
}

static int fragment(u8 *out, u32 frame, u32 pos, u32 frag)
{
	struct pm_video *v = (void *)out;
	u32 size, len;

	memcpy(&size, clip + pos, 4);
	memset(v, 0, sizeof(*v));
	head(&v->h, PM_VIDEO);
	v->session = 7;
	v->frame = frame;
	v->nfrags = (size + PM_VIDEO_PAYLOAD - 1) / PM_VIDEO_PAYLOAD;
	if (frag >= v->nfrags)
		return 0;
	v->frag = frag;
	v->size = size;
	v->flags = pos == s_first_pos ? PM_VIDEO_KEY : 0;
	len = frag + 1u < v->nfrags ? PM_VIDEO_PAYLOAD : size - frag * PM_VIDEO_PAYLOAD;
	memcpy(out + sizeof(*v), clip + pos + 4 + frag * PM_VIDEO_PAYLOAD, len);
	v->aspect = s_test ? 0 : 1778;
	v->sum = adler(out, sizeof(*v) - 4, out + sizeof(*v), len);
	return sizeof(*v) + len;
}

static int next_packet(u8 *out)
{
	u32 now = plat_ms(), size;
	int n;

	if (s_reply_len) {
		n = s_reply_len;
		memcpy(out, s_reply, n);
		s_reply_len = 0;
		return n;
	}
	if (!s_streaming)
		return -1;
	for (; s_nack_next < PM_MAX_FRAGS; s_nack_next++) {
		u32 i = s_nack_next, f = s_nack.frame % 16;
		if (s_history[f].frame != s_nack.frame)
			continue;
		if (!(s_nack.flags & PM_NACK_WHOLE) && !(s_nack.missing[i / 32] >> (i % 32) & 1))
			continue;
		n = fragment(out, s_nack.frame, s_history[f].pos, i);
		if (n) {
			s_nack_next++;
			s_resent++;
			return n;
		}
	}
	if (s_audio_seq * 5 < now - s_stream_start) {
		struct pm_audio *a = (void *)out;
		s16 *pcm = (void *)(out + sizeof(*a));
		int i;
		for (i = 0; i < 480; i++)
			pcm[i] = (i / 2 % 80 < 40 ? 2000 : -2000);
		head(&a->h, PM_AUDIO);
		a->session = 7;
		a->seq = s_audio_seq++;
		a->sum = adler(out, sizeof(*a) - 4, out + sizeof(*a), 960);
		return sizeof(*a) + 960;
	}
	if (s_last.seq && s_last.seq % 6 == 0) {
		struct pm_status *t = (void *)out;
		memset(t, 0, sizeof(*t));
		head(&t->h, PM_STATUS);
		t->session = 7;
		t->seq = s_last.seq;
		t->flags = PM_STATUS_PAD(0);
		t->buttons[0] = s_last.pad[0].buttons;
		s_last.seq = 0;
		return sizeof(*t);
	}
	if (s_frame == STREAM_FRAMES) {
		struct pm_end *e = (void *)out;
		printf("REPLAY sent %lu packets, resent %lu, nacks %lu, inputs %lu\n", (unsigned long)s_sent,
		       (unsigned long)s_resent, (unsigned long)s_nacks, (unsigned long)s_inputs);
		s_streaming = 0;
		head(&e->h, PM_END);
		e->session = 7;
		return sizeof(*e);
	}
	if (s_frame * 1000 / s_fps > now - s_stream_start)
		return -1;
	s_history[s_frame % 16].frame = s_frame;
	s_history[s_frame % 16].pos = s_pos;
	n = fragment(out, s_frame, s_pos, s_frag++);
	if (!n) {
		memcpy(&size, clip + s_pos, 4);
		s_pos += 4 + size;
		if (s_pos >= size_clip)
			s_pos = s_first_pos;
		s_frame++;
		s_frag = 0;
		return -1;
	}
	if (++s_sent % 41 == 0) /* lost */
		out[0] = 0;
	return n;
}

ssize_t __wrap_recvfrom(int fd, void *buf, size_t size, int flags, struct sockaddr *a, socklen_t *l)
{
	struct sockaddr_in *from = (void *)a;

	(void)fd, (void)size, (void)flags, (void)l;
	from->sin_addr.s_addr = HOST_IP;
	from->sin_port = htons(PM_PORT);
	return next_packet(buf);
}

ssize_t __wrap_sendto(int fd, const void *buf, size_t size, int flags, const struct sockaddr *a, socklen_t l)
{
	const struct pm_header *h = buf;

	(void)fd, (void)flags, (void)a, (void)l;
	switch (h->type) {
	case PM_DISCOVER: {
		struct pm_announce *r = (void *)s_reply;
		head(&r->h, PM_ANNOUNCE);
		strcpy(r->name, "fake-pc");
		s_reply_len = sizeof(*r);
		break;
	}
	case PM_PAIR: {
		static int asked;
		struct pm_pair_result *r = (void *)s_reply;
		head(&r->h, PM_PAIR_RESULT);
		s_paired = ++asked > 4;
		r->status = s_paired ? PM_PAIR_OK : PM_PAIR_PENDING;
		s_reply_len = sizeof(*r);
		break;
	}
	case PM_HELLO: {
		struct pm_challenge *r = (void *)s_reply;
		memset(r, 0, sizeof(*r));
		head(&r->h, PM_CHALLENGE);
		r->status = s_paired ? PM_OK : PM_NOT_PAIRED;
		memcpy(r->client_nonce, ((const struct pm_hello *)buf)->client_nonce, 16);
		r->napps = 2;
		strcpy(r->apps[0], "Desktop");
		strcpy(r->apps[1], "Steam");
		s_reply_len = sizeof(*r);
		s_hellos++;
		break;
	}
	case PM_START: {
		struct pm_started *r = (void *)s_reply;
		memset(r, 0, sizeof(*r));
		head(&r->h, PM_STARTED);
		memcpy(r->client_nonce, ((const struct pm_start *)buf)->client_nonce, 16);
		r->session = 7;
		s_reply_len = sizeof(*r);
		s_test = ((const struct pm_start *)buf)->flags & PM_START_TEST;
		/* A "console" that can do 704x400 at the full rate. */
		s_fps = ((const struct pm_start *)buf)->height > 400 ? 30 : ((const struct pm_start *)buf)->fps;
		s_streaming = 1;
		s_stream_start = plat_ms();
		s_frame = s_frag = s_pos = s_audio_seq = 0;
		break;
	}
	case PM_NACK:
		s_nacks++;
		if (((const struct pm_nack *)buf)->flags & PM_NACK_IDR)
			break;
		memcpy(&s_nack, buf, sizeof(s_nack));
		s_nack_next = 0;
		break;
	case PM_INPUT:
		s_inputs++;
		memcpy(&s_last, buf, sizeof(s_last));
		break;
	case PM_STOP:
		s_streaming = 0;
		break;
	}
	return size;
}

int __wrap_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv)
{
	(void)n, (void)r, (void)w, (void)e;
	DelayThread(tv->tv_usec > 2000 ? 2000 : tv->tv_usec);
	return 1;
}

int __wrap_net_init(const struct config *c) { (void)c; return 0; }
void __wrap_net_configure(const struct config *c) { (void)c; }
int __wrap_net_link_up(void) { return 1; }
u32 __wrap_net_address(void) { return 10 | 20u << 24; }
void __wrap_net_mac(u8 mac[6]) { memcpy(mac, "\x00\x04\x1f\x12\x34\x56", 6); }
int __wrap_session_socket(void) { return 3; }

/* What the user "does" in the menus, one press every 0.8 seconds: the
   controller test, pairing, and a stream, which begins with the speed test. */
u32 __wrap_pad_pressed(void)
{
	static const u16 script[] = {0, 0, PAD_CROSS, 0, PAD_DOWN, PAD_DOWN, PAD_DOWN, PAD_CROSS, 0, PAD_UP, PAD_UP, PAD_UP, PAD_CROSS};
	static u32 step, last;

	if (s_streaming || plat_ms() - last < 800)
		return 0;
	last = plat_ms();
	return step < sizeof(script) / sizeof(script[0]) ? script[step++] : PAD_CROSS;
}

/* And with the controller itself. */
void __real_pad_read(struct pm_pad out[2]);
void __wrap_pad_read(struct pm_pad out[2])
{
	static u32 menu_reads;
	const u16 combo = PAD_SELECT | PAD_L1 | PAD_R1;

	__real_pad_read(out);
	out[0].flags = PM_PAD_CONNECTED | PM_PAD_ANALOG;
	out[0].lx = out[0].ly = out[0].rx = out[0].ry = 128;
	out[0].buttons = 0;
	if (!s_streaming) { /* the controller test: show something, then hold Circle */
		menu_reads++;
		out[0].buttons = menu_reads > 150 ? PAD_CIRCLE : PAD_CROSS | PAD_L2;
		out[0].l2 = 90;
		out[0].lx = 220;
		return;
	}
	if (s_test)
		return;
	if (s_frame > 100 && s_frame < 104)
		out[0].buttons = combo | PAD_SQUARE;
	else if (s_frame > 110 && s_frame < 160)
		out[0].buttons = PAD_CROSS | PAD_UP;
	else if (s_frame > 170 && s_frame < 174)
		out[0].buttons = combo | PAD_TRIANGLE;
	else if (s_frame > 180 && s_frame < 210)
		out[0].buttons = PAD_LEFT | PAD_DOWN;
	else if (s_frame > 230 && s_frame < 234)
		out[0].buttons = PAD_SQUARE; /* a 4:3 TV */
	else if (s_frame > 300 && s_frame < 304)
		out[0].buttons = PAD_CROSS;
}
