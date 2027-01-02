/* The whole application against a fake host living behind the socket calls, for
   emulators without a network. Links the normal objects with --wrap; menus are
   operated automatically. Drops some packets so that retransmission runs.

   Two "PCs" take turns, for ever: the speed test, a stream, the other PC, the
   speed test again. tests/make_pack.py makes the clips, one for every size. */
#include <delaythread.h>
#include <kernel.h>
#include <libpad.h>
#include <ps2ip.h>
#include <stdio.h>
#include <string.h>
#include <timer.h>

#include "../src/net.h"
#include "../src/pad.h"
#include "../src/rx.h"
#include "../src/save.h"
#include "../src/session.h"
#include "../src/ui.h"

extern unsigned char clip[];
extern unsigned int size_clip;

#define HOST_IP(n) (10 | (5u + (n)) << 24)
#define STREAM_FRAMES 150

static u8 s_reply[PM_MAX_PACKET];
static u32 s_reply_at;
static int s_reply_len;
static u32 s_from; /* who the program is talking to */
static int s_fps = 30;
static int s_test; /* streaming for the speed test */
static struct pm_input s_last;
static int s_paired[2], s_pc, s_streaming, s_hellos;
static u32 s_stream_start, s_frame, s_frag, s_pos, s_first_pos, s_sent, s_resent, s_nacks, s_inputs;
static struct { u32 frame, pos; } s_history[16];
static struct pm_nack s_nack;
static const u8 *s_clip;
static u32 s_clip_size;
static int s_starts;
static int s_nack_next = PM_MAX_FRAGS;
static u32 s_audio_seq, s_seen;

/* clip[]: repeated { u32 width, height, rate, size; the clip } */
static void choose_clip(const struct pm_start *m)
{
	u32 pos = 0, h[4];

	while (pos < size_clip) {
		memcpy(h, clip + pos, 16);
		s_clip = clip + pos + 16;
		s_clip_size = h[3];
		if (h[0] == m->width && h[1] == m->height && h[2] == m->fps)
			return;
		pos += 16 + h[3];
	}
}

static void head(struct pm_header *h, int type)
{
	h->magic[0] = 'P';
	h->magic[1] = 'M';
	h->version = PM_VERSION;
	h->type = type;
}

/* The quick one, or there is no time left for the decoder while packets arrive. */
static u32 adler(const u8 *a, u32 alen, const u8 *b, u32 blen)
{
	return adler32(adler32(1, a, alen), b, blen);
}

static int fragment(u8 *out, u32 frame, u32 pos, u32 frag)
{
	struct pm_video *v = (void *)out;
	u32 size, len;

	memcpy(&size, s_clip + pos, 4);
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
	v->input = s_seen ? s_seen % 128 + 128 : 0;
	len = frag + 1u < v->nfrags ? PM_VIDEO_PAYLOAD : size - frag * PM_VIDEO_PAYLOAD;
	memcpy(out + sizeof(*v), s_clip + pos + 4 + frag * PM_VIDEO_PAYLOAD, len);
	v->aspect = s_test ? 0 : 1778;
	v->sum = adler(out, sizeof(*v) - 4, out + sizeof(*v), len);
	return sizeof(*v) + len;
}

/* How many packets have been sent but not read, as if this was a real network.
   On the console, more than 64 freeze it (see net_listen()). */
#define BUFFERS 64
static int s_worst, s_reports, s_direct;
static char s_report[108];
static void check_unread(void)
{
	u32 now = plat_ms() - s_stream_start, pos = s_pos, frame, size;
	int n;

	if (!s_streaming)
		return;
	n = now / 5 - s_audio_seq - s_frag;
	for (frame = s_frame; frame * 1000 / s_fps <= now && n < 1000; frame++) {
		memcpy(&size, s_clip + pos, 4);
		n += (size + PM_VIDEO_PAYLOAD - 1) / PM_VIDEO_PAYLOAD;
		pos += 4 + size;
		if (pos >= s_clip_size)
			pos = s_first_pos;
	}
	if (n > s_worst)
		s_worst = n;
}

static int next_packet(u8 *out)
{
	u32 now = plat_ms(), size;
	int n;

	if (s_reply_len && (int)(now - s_reply_at) >= 0) {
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
	if (s_frame == STREAM_FRAMES && !s_test) {
		struct pm_end *e = (void *)out;
		printf("REPLAY sent %lu packets, resent %lu, nacks %lu, inputs %lu\n", (unsigned long)s_sent,
		       (unsigned long)s_resent, (unsigned long)s_nacks, (unsigned long)s_inputs);
		s_streaming = 0;
		head(&e->h, PM_END);
		e->session = 7;
		return sizeof(*e);
	}
#ifndef NO_MUTE
	if (s_test && s_pc && s_starts % 5 == 2)
		return -1; /* a PC that only ever gets its sound across */
#endif
	if (s_frame * 1000 / s_fps + s_frag / 6 * 3 / 2 > now - s_stream_start)
		return -1; /* in bursts of 6, as the hosts do */
	s_history[s_frame % 16].frame = s_frame;
	s_history[s_frame % 16].pos = s_pos;
	n = fragment(out, s_frame, s_pos, s_frag++);
	if (!n) {
		memcpy(&size, s_clip + s_pos, 4);
		s_pos += 4 + size;
		if (s_pos >= s_clip_size)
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
	static u32 turn;
	int n;

	(void)fd, (void)size, (void)l;
	from->sin_port = htons(PM_PORT);
	for (;;) {
		check_unread();
		n = next_packet(buf);
		from->sin_addr.s_addr = s_from;
		if (n > 0 && ++turn % 8) { /* most come straight from the driver */
			static u8 e[42 + PM_MAX_PACKET + 4] __attribute__((aligned(64)));
			memset(e, 0, 42);
			e[12] = 8;
			e[14] = 0x45;
			e[23] = 17;
			memcpy(e + 26, &s_from, 4);
			memcpy(e + 34, &from->sin_port, 2);
			e[36] = 0xc1;
			e[37] = 0x23;
			e[38] = (n + 8) >> 8;
			e[39] = n + 8;
			memcpy(e + 42, buf, n);
			if (net_frame(e, n + 42)) {
				s_direct++;
				continue;
			}
		}
		if (n >= 0 || flags & MSG_DONTWAIT)
			return n;
		DelayThread(1000);
	}
}

ssize_t __wrap_sendto(int fd, const void *buf, size_t size, int flags, const struct sockaddr *a, socklen_t l)
{
	const struct pm_header *h = buf;
	u32 to = ((const struct sockaddr_in *)a)->sin_addr.s_addr;

	(void)fd, (void)flags, (void)l;
	if (h->type != PM_DISCOVER) {
		s_pc = to == HOST_IP(1);
		s_from = to;
	}
	switch (h->type) {
	case PM_DISCOVER: {
		struct pm_announce *r = (void *)s_reply;
		head(&r->h, PM_ANNOUNCE);
		s_pc ^= 1;
		s_from = HOST_IP(s_pc);
		strcpy(r->name, s_pc ? "pc-b" : "pc-a");
		s_reply_len = sizeof(*r);
		break;
	}
	case PM_PAIR: {
		static int asked[2];
		struct pm_pair_result *r = (void *)s_reply;
		head(&r->h, PM_PAIR_RESULT);
		s_paired[s_pc] = ++asked[s_pc] > 4;
		r->status = s_paired[s_pc] ? PM_PAIR_OK : PM_PAIR_PENDING;
		s_reply_len = sizeof(*r);
		break;
	}
	case PM_HELLO: {
		struct pm_challenge *r = (void *)s_reply;
		memset(r, 0, sizeof(*r));
		head(&r->h, PM_CHALLENGE);
		r->status = s_paired[s_pc] ? PM_OK : PM_NOT_PAIRED;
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
		s_reply_at = plat_ms() + 100; /* the picture is quicker than the answer */
		s_reply_len = sizeof(*r);
		s_test = ((const struct pm_start *)buf)->flags & PM_START_TEST;
		s_fps = ((const struct pm_start *)buf)->fps;
		choose_clip(buf);
		s_starts++;
		s_stream_start = plat_ms();
		s_frame = s_frag = s_pos = s_audio_seq = 0;
		s_streaming = 1;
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
		s_seen = ((const struct pm_input *)buf)->seq;
		memcpy(&s_last, buf, sizeof(s_last));
		break;
	case PM_REPORT:
		snprintf(s_report, sizeof(s_report), "%s", ((const struct pm_report *)buf)->text);
		s_reports++;
		break;
	case PM_STOP:
		check_unread();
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
int __wrap_bind(int s, const struct sockaddr *a, socklen_t l) { (void)s, (void)a, (void)l; return 0; }
int __wrap_getsockname(int s, struct sockaddr *a, socklen_t *l)
{
	(void)s, (void)l;
	((struct sockaddr_in *)a)->sin_port = htons(0xc123);
	return 0;
}

/* The emulator decodes far quicker than the console. Take the time the real one
   might need, so that some sizes are too much for it. */
#ifndef US_PER_BLOCK
#define US_PER_BLOCK 6
#endif
int __real_MPEG_DecodeAccessUnit(void);
int __wrap_MPEG_DecodeAccessUnit(void)
{
	u32 start = cpu_ticks(), w, h;
	int ok = __real_MPEG_DecodeAccessUnit();

	memcpy(&w, s_clip - 16, 4);
	memcpy(&h, s_clip - 12, 4);
	while (cpu_ticks() - start < w * h / 256 * US_PER_BLOCK * 295)
		;
	return ok;
}

/* The menus. Everything else just gets Cross from time to time. */
int __real_ui_menu(const char *title, const struct ui_item *items, int n, int *sel, const char *hint, int frames);
int __wrap_ui_menu(const char *title, const struct ui_item *items, int n, int *sel, const char *hint, int frames)
{
	static struct ui_item shown[14];
	static int round, visits;
	char text[64];
	int i, want = UI_BACK;

	(void)frames;
	snprintf(text, sizeof(text), "%d.%d direct %d unread %d%s", round, visits, s_direct, s_worst, s_worst > BUFFERS ? " FROZEN" : "");
	if (title && !strncmp(title, "Choose", 6)) {
		/* a stream, the speed test, back; and the other way around */
		int step = (visits++ + round) % 2;
		if (visits <= 2)
			want = step ? n - 1 : 0;
	} else {
		visits = 0;
		want = round++ % 2;
		for (i = 0; i < n && strcmp(items[i].label, want ? "pc-b" : "pc-a"); i++)
			;
		want = i;
	}
	if (want >= 0)
		*sel = want;
	/* and the last thing that was reported to the PC */
	memcpy(shown, items, (n > 14 ? 14 : n) * sizeof(*items));
	for (i = 0; i < 3 && i < n; i++) {
		snprintf(shown[i].label, 37, "%.*s", 36, strlen(s_report) > (size_t)i * 36 ? s_report + i * 36 : "");
		shown[i].value[0] = 0;
	}
	__real_ui_menu(text, shown, n > 14 ? 14 : n, sel, hint, 120);
	return want;
}

u32 __wrap_pad_pressed(void)
{
	static u32 last;

	if (s_streaming || plat_ms() - last < 1200)
		return 0;
	last = plat_ms();
	return PAD_CROSS;
}

/* And with the controller itself. Every other stream is left from the console. */
void __real_pad_read(struct pm_pad out[2]);
void __wrap_pad_read(struct pm_pad out[2])
{
	const u16 combo = PAD_SELECT | PAD_L1 | PAD_R1;

	__real_pad_read(out);
	out[0].flags = PM_PAD_CONNECTED | PM_PAD_ANALOG;
	out[0].lx = out[0].ly = out[0].rx = out[0].ry = 128;
	out[0].buttons = 0;
	if (!s_streaming || s_test)
		return;
	if (s_frame > 30 && s_frame < 34)
		out[0].buttons = combo | PAD_SQUARE;
	else if (s_frame > 40 && s_frame < 60)
		out[0].buttons = PAD_CROSS | PAD_UP;
	else if (s_frame > 70 && s_pc)
		out[0].buttons = combo | PAD_START;
}
