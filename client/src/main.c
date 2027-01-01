#include <iopcontrol.h>
#include <iopheap.h>
#include <kernel.h>
#include <loadfile.h>
#include <malloc.h>
#include <ps2ip.h>
#include <sbv_patches.h>
#include <sifrpc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <timer.h>

#include "audio.h"
#include "net.h"
#include "pad.h"
#include "save.h"
#include "session.h"
#include "sha256.h"
#include "ui.h"
#include "libmpeg.h"
#include "video.h"

/* Lower numbers run first. The network stack sits at 0x56-0x59. Decoding
   busy-waits on the IPU, so everything else has to be able to interrupt it. */
#define PRIO_INPUT 0x50
#define PRIO_NET 0x5a
#define PRIO_DECODE 0x60

#define CLIENT_TIMEOUT_MS 5000

extern void *_gp;

static struct config s_cfg;
static struct session s_session;
static u8 *s_rx_memory;
static int s_sock = -1;

/* ---- platform hooks for session.c ---- */

uint32_t plat_ms(void)
{
	/* Not clock(): clock_t has 32 bits here and wraps after 71 minutes. */
	return (uint32_t)(GetTimerSystemTime() / (kBUSCLK / 1000));
}

static u8 s_pool[32];

/* There is no hardware random generator. Collect the timing of button
   presses, which nobody controls to the nanosecond, and the MAC address. */
static void stir(const void *data, int len)
{
	struct sha256 s;
	u32 ticks = cpu_ticks();

	sha256_init(&s);
	sha256_add(&s, s_pool, sizeof(s_pool));
	sha256_add(&s, &ticks, sizeof(ticks));
	sha256_add(&s, data, len);
	sha256_end(&s, s_pool);
}

void plat_random(uint8_t *out, int len)
{
	u8 block[32];
	int i;

	for (i = 0; i < len; i++) {
		if (i % 32 == 0) {
			stir("out", 3);
			hmac_sha256(s_pool, 32, "random", 6, NULL, 0, block);
		}
		out[i] = block[i % 32];
	}
}

/* ---- streaming ---- */

#define COMBO (PAD_SELECT | PAD_L1 | PAD_R1) /* held for everything that is not for the game */
#define HINT_MS 6000

static volatile int s_running; /* cleared to make the threads finish */
static volatile int s_quit, s_stats, s_adjust, s_fit_changed;
static volatile u32 s_decode_us;
static struct pm_pad s_pads[2]; /* as last read, for the overlay */
static int s_frame_sema, s_done_sema;
static u8 s_net_stack[16384] __attribute__((aligned(16)));
static u8 s_input_stack[16384] __attribute__((aligned(16)));

static void net_thread(void *arg)
{
	(void)arg;
	while (s_running) {
		if (session_pump(&s_session, 5) || s_session.ended)
			SignalSema(s_frame_sema);
		if (plat_ms() - s_session.last_packet_ms > CLIENT_TIMEOUT_MS) {
			s_session.ended = 2;
			SignalSema(s_frame_sema);
		}
	}
	SignalSema(s_done_sema);
	ExitDeleteThread();
}

static int clamp(int v, int low, int high)
{
	return v < low ? low : v > high ? high : v;
}

/* One step of "adjust picture". Returns 0 when the user is done. */
static int adjust(struct video_fit *f, u32 pressed, u16 held)
{
	int dx = !!(pressed & PAD_RIGHT) - !!(pressed & PAD_LEFT);
	int dy = !!(pressed & PAD_UP) - !!(pressed & PAD_DOWN);

	if (held & (PAD_R1 | PAD_R2)) {
		f->x = clamp(f->x + dx, -FIT_SHIFT, FIT_SHIFT);
		f->y = clamp(f->y - dy, -FIT_SHIFT, FIT_SHIFT);
	} else {
		f->w = clamp(f->w + dx, FIT_MIN, 100);
		f->h = clamp(f->h + dy, FIT_MIN, 100);
	}
	if (pressed & PAD_SQUARE)
		f->tv43 ^= 1;
	if (pressed & PAD_TRIANGLE)
		f->fill ^= 1;
	return !(pressed & (PAD_CROSS | PAD_CIRCLE));
}

static void input_thread(void *arg)
{
	struct pm_pad pad[2];
	u16 before = 0;
	int ignore = 0; /* until everything is released, so that no press leaks into the game */

	(void)arg;
	while (s_running) {
		u16 now, fresh;
		u32 edges;

		WaitSema(video_vsync_sema);
		pad_read(pad);
		memcpy(s_pads, pad, sizeof(s_pads));
		now = pad[0].buttons;
		fresh = now & ~before;
		before = now;
		edges = pad_edges(pad);

		if (s_adjust) {
			if (!ignore) {
				s_fit_changed = 1;
				s_adjust = adjust(&s_cfg.fit, edges, now);
			}
			if (ignore && !now)
				ignore = 0;
			else if (!s_adjust)
				ignore = 1;
			memset(pad, 0, sizeof(pad));
		} else if ((now & COMBO) == COMBO) {
			if (fresh && now & PAD_START) {
				s_quit = 1;
				SignalSema(s_frame_sema);
			}
			if (fresh && now & PAD_SQUARE)
				s_stats ^= 1;
			if (fresh && now & PAD_TRIANGLE)
				s_adjust = 1;
			ignore = 1;
		}
		if (ignore) {
			if (!now)
				ignore = 0;
			memset(pad, 0, sizeof(pad)); /* do not leave anything held on the host */
		}
		session_input(&s_session, pad, s_decode_us);
		pad_rumble(0, s_session.rumble[0], s_session.rumble[1]);
		pad_rumble(1, s_session.rumble[2], s_session.rumble[3]);
	}
	pad_rumble(0, 0, 0);
	pad_rumble(1, 0, 0);
	SignalSema(s_done_sema);
	ExitDeleteThread();
}

static void spawn(void (*func)(void *), void *stack, int size, int priority)
{
	ee_thread_t th;

	memset(&th, 0, sizeof(th));
	th.func = func;
	th.stack = stack;
	th.stack_size = size;
	th.gp_reg = &_gp;
	th.initial_priority = priority;
	StartThread(CreateThread(&th), NULL);
}

#define LINE(o) (o)->line[(o)->n++], sizeof((o)->line[0])
#define UL(x) (unsigned long)(x)

/* Both ends of the controller's journey: what the console reads, and what the
   PC says it has received and done with it. */
static void describe_input(struct ui_overlay *o)
{
	static const char *const stick[] = {"", " Stick"};
	const struct pm_status *st = &s_session.status;
	const struct pm_pad *p = &s_pads[0];
	char names[64];
	int port = !(s_pads[0].flags & PM_PAD_CONNECTED) && s_pads[1].flags & PM_PAD_CONNECTED;
	int moved;

	p = &s_pads[port];
	moved = p->flags & PM_PAD_ANALOG && (abs(p->lx - 128) > 40 || abs(p->ly - 128) > 40 ||
					     abs(p->rx - 128) > 40 || abs(p->ry - 128) > 40);
	if (!(p->flags & PM_PAD_CONNECTED)) {
		o->color[o->n] = COL_BAD;
		snprintf(LINE(o), "PS2: no controller found");
	} else {
		snprintf(LINE(o), "PS2 pad %d: %s%s", port + 1,
			 p->buttons || moved ? pad_names(names, sizeof(names), p->buttons) : "-", stick[moved]);
	}

	o->color[o->n] = COL_BAD;
	if (!s_session.status_ms) {
		snprintf(LINE(o), "PC: no reply about input yet");
	} else if (plat_ms() - s_session.status_ms > 1500) {
		snprintf(LINE(o), "PC: input is not arriving!");
	} else if (st->flags & PM_STATUS_NO_DRIVER && !(st->flags & PM_STATUS_MOUSE(port))) {
		snprintf(LINE(o), "PC: ViGEmBus driver not installed");
	} else if (st->flags & PM_STATUS_BROKEN && !(st->flags & PM_STATUS_MOUSE(port))) {
		snprintf(LINE(o), "PC: cannot create a controller");
	} else {
		o->color[o->n] = COL_TITLE;
		snprintf(LINE(o), "PC got %lums: %s", UL(s_session.rtt_ms),
			 st->buttons[port] ? pad_names(names, sizeof(names), st->buttons[port]) : "-");
		o->color[o->n] = COL_TITLE;
		snprintf(LINE(o), "PC mode: %s", st->flags & PM_STATUS_MOUSE(port) ? "mouse"
			 : st->flags & PM_STATUS_PAD(port) ? "Xbox controller" : "waiting for a controller");
	}
}

/* Everything measured since the stream began; used by the speed test. */
struct result {
	u32 ms, frames, shown, lost, bytes;
	u64 decode, wait, motion, color; /* sums over shown frames, in cycles */
	u32 worst;
};

static u32 average_us(u64 cycles, u32 frames)
{
	return frames ? (u32)(cycles / frames / 295) : 0; /* 294.912 MHz */
}

/* Redraws the overlay when it is due. Returns whether there is one. */
static int update_overlay(u32 started, const char *test)
{
	static struct ui_overlay o;
	static u32 drawn, since, bytes, frames, fps, kbps;
	static int visible;
	u32 now = plat_ms(), dt;

	if (now - started < 50) { /* a new stream */
		since = now;
		bytes = frames = fps = kbps = visible = 0;
	}
	frames++;
	dt = now - since;
	if (dt >= 500) {
		fps = (frames * 1000 + dt / 2) / dt;
		kbps = (s_session.bytes - bytes) * 8 / dt;
		since = now;
		bytes = s_session.bytes;
		frames = 0;
	}
	if (now - drawn < 100)
		return visible;
	drawn = now;

	memset(&o, 0, sizeof(o));
	if (test) {
		snprintf(LINE(&o), "%s", test);
		snprintf(LINE(&o), "decode %lu.%lu ms   Circle: cancel", UL(s_decode_us / 1000), UL(s_decode_us / 100 % 10));
	} else if (s_adjust) {
		const struct video_fit *f = &s_cfg.fit;
		o.color[0] = o.color[1] = COL_TITLE;
		snprintf(LINE(&o), "Size %d%% x %d%%   Position %d, %d", f->w, f->h, f->x, f->y);
		snprintf(LINE(&o), "TV %s   %s", f->tv43 ? "4:3" : "16:9", f->fill ? "Fill the screen" : "Keep proportions");
		snprintf(LINE(&o), "D-pad: size   R1 + D-pad: position");
		snprintf(LINE(&o), "Square: TV shape  Triangle: fill");
		snprintf(LINE(&o), "Cross: done");
	} else if (s_stats) {
		snprintf(LINE(&o), "%lu fps  %lu.%lu Mbps  lost %lu", UL(fps), UL(kbps / 1000), UL(kbps / 100 % 10),
			 UL(s_session.rx.lost));
		snprintf(LINE(&o), "decode %lu.%lu ms", UL(s_decode_us / 1000), UL(s_decode_us / 100 % 10));
		describe_input(&o);
	} else if (now - started < HINT_MS) {
		snprintf(LINE(&o), "Hold Select + L1 + R1 and press");
		snprintf(LINE(&o), "Triangle: fit the picture to the TV");
		snprintf(LINE(&o), "Square: statistics and input check");
		snprintf(LINE(&o), "Start: leave");
	}
	if (o.n || visible)
		ui_overlay(&o);
	visible = o.n;
	return visible;
}

/* Runs until the stream ends, or for `limit` ms. */
static void stream(struct result *res, u32 limit, const char *test)
{
	int need_key = 0, overlay = 0;
	u32 started = plat_ms();

	memset(res, 0, sizeof(*res));
	s_running = 1;
	s_quit = s_adjust = s_fit_changed = 0;
	s_decode_us = 0;
	video_present(0, 0);
	audio_start();
	spawn(net_thread, s_net_stack, sizeof(s_net_stack), PRIO_NET);
	spawn(input_thread, s_input_stack, sizeof(s_input_stack), PRIO_INPUT);

	while (!s_quit && !s_session.ended && (!limit || plat_ms() - started < limit)) {
		struct rx_slot *slot = rx_take(&s_session.rx);
		int show, ok;
		u32 t;

		if (test && s_pads[0].buttons & PAD_CIRCLE)
			s_quit = 1;
		if (!slot) {
			WaitSema(s_frame_sema);
			continue;
		}
		if (need_key && !slot->key) {
			rx_release(slot);
			continue;
		}
		/* When behind, skip showing frames to catch up. */
		show = rx_ready(&s_session.rx) < 2;
		ok = video_decode(slot->data, slot->size, show);
		rx_release(slot);
		need_key = !ok;
		if (!ok) {
			rx_lost_reference(&s_session.rx);
			continue;
		}
		res->frames++;
		if (show) {
			const MPEGTimes *m = MPEG_LastTimes();
			t = m->m_Total / 295;
			s_decode_us = s_decode_us ? (s_decode_us * 15 + t) / 16 : t;
			res->shown++;
			res->decode += m->m_Total;
			res->wait += m->m_Wait;
			res->motion += m->m_Motion;
			res->color += m->m_Color;
			if (t > res->worst)
				res->worst = t;
		}
		overlay = update_overlay(started, test);
		video_set_fit(&s_cfg.fit, s_session.aspect);
		if (show)
			video_present(1, overlay);
	}
	res->ms = plat_ms() - started;
	res->lost = s_session.rx.lost;
	res->bytes = s_session.bytes;

	s_running = 0;
	WaitSema(s_done_sema);
	WaitSema(s_done_sema);
	audio_stop();
	video_present(0, 0);
	if (test)
		return;
	if (!s_session.ended)
		session_stop(&s_session);
	if (s_session.ended == 2)
		ui_message("Connection lost", "Nothing has been received from the PC for five seconds.");
	else if (s_session.ended)
		ui_message("Stream ended", "The PC ended the stream.");
}

/* ---- menus ---- */

/* In the order the settings file numbers them, and by size. */
static const u16 s_widths[] = {640, 512, 320, 704}, s_heights[] = {448, 224, 480};
static const u8 s_width_order[] = {2, 1, 0, 3}, s_height_order[] = {1, 0, 2};

static int allowed(int w, int h)
{
	int max_w, max_h;

	video_max(&max_w, &max_h);
	return w <= max_w && h <= max_h;
}

/* The next allowed index in the given order, wrapping around. */
static int next_size(const u16 *sizes, const u8 *order, int n, int now, int step, int is_height)
{
	int i;

	for (i = 0; i < n && order[i] != now; i++)
		;
	do
		i = (i + step + n) % n;
	while (!(is_height ? allowed(0, sizes[order[i]]) : allowed(sizes[order[i]], 0)));
	return order[i];
}

static void ip_text(char *out, int size, u32 ip)
{
	const u8 *b = (const u8 *)&ip;

	snprintf(out, size, "%d.%d.%d.%d", b[0], b[1], b[2], b[3]);
}

static void save(void)
{
	if (save_store(&s_cfg) < 0)
		ui_message("Not saved", "Settings could not be written to a memory card. They will be lost when the console is turned off.");
}

static const char *error_text(int code)
{
	switch (code) {
	case SESSION_BUSY:
		return "The PC is already streaming to another console.";
	case SESSION_TIMEOUT:
		return "The PC did not answer. Check that PS2-EmotionStream is running there and that its firewall allows UDP port 48100.";
	default:
		return "The PC could not start the stream. Its window shows the reason.";
	}
}

struct pin_wait {
	char text[UI_COLS + 1];
	u32 pin;
};

static int show_pin(void *arg)
{
	struct pin_wait *w = arg;

	ui_begin("Pairing");
	ui_text(0, 2, COL_TEXT, "Type this PIN on the PC, in the");
	ui_text(0, 3, COL_TEXT, "PS2-EmotionStream window:");
	ui_text(14, 6, COL_TITLE, "%03lu %03lu", (unsigned long)(w->pin / 1000), (unsigned long)(w->pin % 1000));
	ui_end("O Cancel");
	return pad_pressed() & PAD_CIRCLE;
}

static int pair(u32 ip)
{
	struct pin_wait w;
	char name[PM_NAME_LEN];
	u8 mac[6];
	int r;

	if (!s_cfg.have_key) {
		plat_random(s_cfg.key, sizeof(s_cfg.key));
		s_cfg.have_key = 1;
	}
	net_mac(mac);
	snprintf(name, sizeof(name), "PS2 %02X%02X%02X", mac[3], mac[4], mac[5]);
	w.pin = session_pin(s_cfg.key);
	r = session_pair(s_sock, ip, s_cfg.key, name, show_pin, &w);
	if (r == SESSION_OK)
		save();
	else if (r == SESSION_FAILED)
		ui_message("Pairing refused", "The PIN typed on the PC was wrong.");
	else if (r != SESSION_CANCELLED)
		ui_message("Pairing failed", error_text(r));
	return r;
}

static void stream_settings(struct stream_config *cfg, int app)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->width = s_widths[s_cfg.width];
	cfg->height = s_heights[s_cfg.height];
	cfg->kbps = s_cfg.kbps;
	cfg->fps = s_cfg.fps;
	cfg->audio = s_cfg.audio;
	cfg->wide = !s_cfg.fit.tv43; /* only matters to hosts that do not know PM_START_FIT */
	cfg->app = app;
	cfg->flags = PM_START_FIT;
}

/* ---- speed test ---- */

#define STEP_MS 5000

static const struct {
	u16 w, h;
	u8 half; /* of the refresh rate */
	u16 kbps;
} s_steps[] = {
	{512, 448, 0, 6000}, {640, 448, 0, 6000}, {640, 448, 0, 10000}, {704, 480, 0, 8000},
	{704, 480, 0, 12000}, {704, 480, 0, 18000}, {704, 480, 1, 12000},
	/* more than can be shown, to see how much there is in reserve */
	{1024, 576, 1, 10000}, {1280, 720, 1, 12000},
};
#define NSTEPS (int)(sizeof(s_steps) / sizeof(s_steps[0]))

/* Streams a test picture with one setting after the other. `challenge` is used up. */
static void speed_test(u32 ip, struct pm_challenge *challenge)
{
	static struct result res[NSTEPS];
	int i, r, n = 0, best = -1, step_of[NSTEPS], full = video_refresh();
	char text[108];
	u32 b;

	for (i = 0; i < NSTEPS; i++) {
		struct stream_config cfg;
		struct result *t = &res[n];
		u32 frames_wanted;

		if (s_steps[i].w <= 704 && !allowed(s_steps[i].w, s_steps[i].h))
			continue;
		stream_settings(&cfg, 0);
		cfg.width = s_steps[i].w;
		cfg.height = s_steps[i].h;
		cfg.fps = s_steps[i].half ? full / 2 : full;
		cfg.kbps = s_steps[i].kbps;
		cfg.flags |= PM_START_TEST;
		r = session_start(&s_session, s_sock, ip, s_cfg.key, challenge, &cfg, s_rx_memory, ui_busy, "Speed test");
		if (r != SESSION_OK) {
			if (r != SESSION_CANCELLED)
				ui_message("Speed test", error_text(r));
			break;
		}
		snprintf(text, sizeof(text), "Test %d/%d: %dx%d %dfps %dMbps", i + 1, NSTEPS, cfg.width, cfg.height, cfg.fps, cfg.kbps / 1000);
		stream(t, STEP_MS, text);
		if (!s_session.ended) {
			u32 us = average_us(t->decode, t->shown), kbps = t->bytes / t->ms * 8;
			snprintf(text, sizeof(text), "%dx%d@%d %dk: %lu.%lu ms (ipu %lu cpu %lu csc %lu) max %lu, %lu/%lu, lost %lu, %luk",
				 cfg.width, cfg.height, cfg.fps, cfg.kbps, UL(us / 1000), UL(us / 100 % 10),
				 UL(average_us(t->wait, t->shown)), UL(average_us(t->motion, t->shown)),
				 UL(average_us(t->color, t->shown)), UL(t->worst), UL(t->shown), UL(t->frames), UL(t->lost), UL(kbps));
			session_report(&s_session, text);
			session_stop(&s_session);
			/* Good enough to play with: some time to spare, nothing skipped or lost. */
			frames_wanted = cfg.fps * (t->ms - 700) / 1000;
			if (allowed(cfg.width, cfg.height) && us * cfg.fps < 850000 && t->lost < 3 &&
			    t->shown > frames_wanted * 9 / 10 &&
			    (best < 0 || !s_steps[i].half || s_steps[step_of[best]].half))
				best = n;
			step_of[n++] = i;
		}
		if (s_quit || s_session.ended)
			break;
		if (session_hello(s_sock, ip, s_cfg.key, challenge, ui_busy, "Speed test") != SESSION_OK)
			break;
	}
	if (!n)
		return;

	pad_pressed();
	do {
		ui_begin("Speed test");
		ui_text(0, 0, COL_DIM, "picture      Mbps  decode  could do");
		for (i = 0; i < n; i++) {
			int k = step_of[i];
			u32 us = average_us(res[i].decode, res[i].shown);
			ui_text(0, 1 + i, i == best ? COL_TITLE : COL_TEXT, "%4dx%-3d @%d %3d %4lu.%lums %4lufps%s", s_steps[k].w, s_steps[k].h,
				s_steps[k].half ? full / 2 : full, s_steps[k].kbps / 1000, UL(us / 1000), UL(us / 100 % 10),
				UL(us ? 1000000 / us : 0), res[i].lost > 2 ? "!" : "");
		}
		ui_text(0, 10, COL_DIM, "! = packets lost on the network.");
		ui_text(0, 11, COL_DIM, "The PC has this list in its log.");
		if (best >= 0)
			ui_text(0, 12, COL_TITLE, "Best: %dx%d %dfps %dMbps", s_steps[step_of[best]].w, s_steps[step_of[best]].h,
				s_steps[step_of[best]].half ? full / 2 : full, s_steps[step_of[best]].kbps / 1000);
		ui_end(best >= 0 ? "X Use the best one   O Change nothing" : "O Back");
		WaitSema(video_vsync_sema);
		b = pad_pressed();
	} while (!(b & (PAD_CROSS | PAD_CIRCLE)));
	if (b & PAD_CROSS && best >= 0) {
		int k = step_of[best];
		for (i = 0; i < 4; i++)
			if (s_widths[i] == s_steps[k].w)
				s_cfg.width = i;
		for (i = 0; i < 3; i++)
			if (s_heights[i] == s_steps[k].h)
				s_cfg.height = i;
		s_cfg.fps = s_steps[k].half ? full / 2 : full;
		s_cfg.kbps = s_steps[k].kbps;
		save();
	}
}

static void connect_to(u32 ip)
{
	static struct pm_challenge challenge;
	static struct ui_item items[PM_MAX_APPS + 1];
	struct stream_config cfg;
	struct result res;
	int r, i, sel = 0;

	memset(&challenge, 0, sizeof(challenge));
	r = s_cfg.have_key ? session_hello(s_sock, ip, s_cfg.key, &challenge, ui_busy, "Connecting") : SESSION_NOT_PAIRED;
	if (r == SESSION_NOT_PAIRED) {
		if (pair(ip) != SESSION_OK)
			return;
		r = session_hello(s_sock, ip, s_cfg.key, &challenge, ui_busy, "Connecting");
	}
	if (r == SESSION_CANCELLED)
		return;
	if (r != SESSION_OK) {
		ui_message("Cannot connect", error_text(r));
		return;
	}
	if (s_cfg.host != ip) {
		s_cfg.host = ip;
		save();
	}

	for (;;) {
		memset(items, 0, sizeof(items));
		for (i = 0; i < challenge.napps; i++)
			snprintf(items[i].label, sizeof(items[i].label), "%.*s", PM_NAME_LEN - 1, challenge.apps[i]);
		strcpy(items[i].label, "Speed test (about a minute)");
		r = ui_menu("Choose what to stream", items, challenge.napps + 1, &sel, "X Start  O Back", 0);
		if (r == UI_BACK)
			return;
		if (r < 0)
			continue;

		if (r == challenge.napps) {
			speed_test(ip, &challenge);
		} else {
			stream_settings(&cfg, sel);
			r = session_start(&s_session, s_sock, ip, s_cfg.key, &challenge, &cfg, s_rx_memory, ui_busy, "Starting the stream");
			if (r == SESSION_OK) {
				stream(&res, 0, NULL);
				if (s_fit_changed)
					save();
			} else if (r != SESSION_CANCELLED) {
				ui_message("Cannot start", error_text(r));
			}
		}

		/* Each start uses up a challenge. */
		if (session_hello(s_sock, ip, s_cfg.key, &challenge, ui_busy, "Reconnecting") != SESSION_OK)
			return;
	}
}

/* Shows what the controllers send, without needing a PC. */
static void test_controllers(void)
{
	struct pm_pad p[2];
	char names[100];
	int i, held = 0;

	while (held < 40) {
		pad_read(p);
		held = p[0].buttons & PAD_CIRCLE || p[1].buttons & PAD_CIRCLE ? held + 1 : 0;
		ui_begin("Test controllers");
		for (i = 0; i < 2; i++) {
			int row = i * 7;
			if (!(p[i].flags & PM_PAD_CONNECTED)) {
				ui_text(0, row, COL_DIM, "Port %d: nothing connected", i + 1);
				continue;
			}
			ui_text(0, row, COL_TITLE, "Port %d: %s", i + 1, p[i].flags & PM_PAD_ANALOG ? "analog controller" : "digital controller");
			ui_text(0, row + 1, COL_TEXT, "%s", pad_names(names, sizeof(names), p[i].buttons));
			if (p[i].flags & PM_PAD_ANALOG) {
				ui_text(0, row + 2, COL_DIM, "Left  x");
				ui_bar(8, row + 2, 12, p[i].lx, 255);
				ui_text(21, row + 2, COL_DIM, "y");
				ui_bar(23, row + 2, 12, p[i].ly, 255);
				ui_text(0, row + 3, COL_DIM, "Right x");
				ui_bar(8, row + 3, 12, p[i].rx, 255);
				ui_text(21, row + 3, COL_DIM, "y");
				ui_bar(23, row + 3, 12, p[i].ry, 255);
				ui_text(0, row + 4, COL_DIM, "L2");
				ui_bar(8, row + 4, 12, p[i].l2, 255);
				ui_text(21, row + 4, COL_DIM, "R2");
				ui_bar(24, row + 4, 11, p[i].r2, 255);
			}
			pad_rumble(i, !!(p[i].buttons & PAD_L2), p[i].buttons & PAD_R2 ? (p[i].r2 ? p[i].r2 : 255) : 0);
		}
		ui_end("L2/R2 Rumble   Hold O to go back");
		WaitSema(video_vsync_sema);
	}
	pad_rumble(0, 0, 0);
	pad_rumble(1, 0, 0);
	while (pad_pressed()) /* the Circle still held must not count in the menu */
		;
}

static int cycle(int value, int step, int count)
{
	return (value + step + count) % count;
}

static void settings(void)
{
	static const int rates[] = {1500, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 10000, 12000, 15000};
	const int nrates = sizeof(rates) / sizeof(rates[0]);
	struct ui_item it[10];
	int sel = 0, r, step, i, full = video_refresh();

	for (;;) {
		memset(it, 0, sizeof(it));
		strcpy(it[0].label, "Horizontal resolution");
		snprintf(it[0].value, sizeof(it[0].value), "%d", s_widths[s_cfg.width]);
		strcpy(it[1].label, "Vertical resolution");
		snprintf(it[1].value, sizeof(it[1].value), "%d", s_heights[s_cfg.height]);
		strcpy(it[2].label, "Frame rate");
		snprintf(it[2].value, sizeof(it[2].value), "%d", s_cfg.fps);
		strcpy(it[3].label, "Bit rate");
		snprintf(it[3].value, sizeof(it[3].value), "%d.%d Mbps", s_cfg.kbps / 1000, s_cfg.kbps / 100 % 10);
		strcpy(it[4].label, "TV shape");
		strcpy(it[4].value, s_cfg.fit.tv43 ? "4:3" : "16:9");
		strcpy(it[5].label, "Sound");
		strcpy(it[5].value, s_cfg.audio ? "On" : "Off");
		strcpy(it[6].label, "Picture");
		strcpy(it[6].value, s_cfg.fit.fill ? "Fill the screen" : "Keep proportions");
		strcpy(it[7].label, "Get address automatically");
		strcpy(it[7].value, s_cfg.dhcp ? "Yes" : "No");
		strcpy(it[8].label, "Own address");
		ip_text(it[8].value, sizeof(it[8].value), s_cfg.ip);
		strcpy(it[9].label, "Netmask");
		ip_text(it[9].value, sizeof(it[9].value), s_cfg.netmask);

		r = ui_menu("Settings", it, s_cfg.dhcp ? 8 : 10, &sel, "Left/Right Change  O Save", 0);
		if (r == UI_BACK)
			break;
		step = r == UI_LEFT ? -1 : 1;
		switch (sel) {
		case 0:
			s_cfg.width = next_size(s_widths, s_width_order, 4, s_cfg.width, step, 0);
			break;
		case 1:
			s_cfg.height = next_size(s_heights, s_height_order, 3, s_cfg.height, step, 1);
			break;
		case 2:
			s_cfg.fps = s_cfg.fps == full ? full / 2 : full;
			break;
		case 3:
			for (i = 0; i < nrates - 1 && rates[i] < s_cfg.kbps; i++)
				;
			s_cfg.kbps = rates[cycle(i, step, nrates)];
			break;
		case 4:
			s_cfg.fit.tv43 ^= 1;
			break;
		case 5:
			s_cfg.audio ^= 1;
			break;
		case 6:
			s_cfg.fit.fill ^= 1;
			break;
		case 7:
			s_cfg.dhcp ^= 1;
			break;
		case 8:
			ui_edit_ip("Own address", &s_cfg.ip);
			break;
		case 9:
			ui_edit_ip("Netmask", &s_cfg.netmask);
			break;
		}
	}
	net_configure(&s_cfg);
	save();
}

/* Waits for a cable and an address. Returns 0 if the user gave up. */
static int wait_for_network(void)
{
	while (!net_address()) {
		int i;

		for (i = 0; i < 6; i++)
			WaitSema(video_vsync_sema);
		if (ui_busy(net_link_up() ? "Waiting for a network address" : "Waiting for the network cable"))
			return 0;
	}
	return 1;
}

static void main_menu(int have_net)
{
	static struct host hosts[8];
	struct ui_item it[14];
	int nhosts = 0, sel = 0, searched = 0;

	for (;;) {
		int n = 0, i, r, first_action;
		char title[40], ip[16];

		if (have_net && !searched) {
			if (wait_for_network()) {
				ui_busy("Looking for PCs");
				nhosts = session_discover(s_sock, hosts, 8, 1000);
			}
			searched = 1;
			sel = 0;
		}
		for (i = 0; i < nhosts; i++) /* the last one used goes first */
			if (hosts[i].ip == s_cfg.host && i) {
				struct host h = hosts[i];
				hosts[i] = hosts[0];
				hosts[0] = h;
			}

		memset(it, 0, sizeof(it));
		for (i = 0; i < nhosts; i++, n++) {
			snprintf(it[n].label, sizeof(it[n].label), "%s", hosts[i].name);
			ip_text(it[n].value, sizeof(it[n].value), hosts[i].ip);
		}
		first_action = n;
		if (have_net) {
			strcpy(it[n++].label, "Search again");
			strcpy(it[n++].label, "Enter an address");
		}
		strcpy(it[n++].label, "Test controllers");
		strcpy(it[n++].label, "Settings");
		strcpy(it[n++].label, "Credits");
		strcpy(it[n++].label, "Exit");

		if (have_net) {
			ip_text(ip, sizeof(ip), net_address());
			snprintf(title, sizeof(title), "PS2-EmotionStream  %s", ip);
		} else {
			snprintf(title, sizeof(title), "PS2-EmotionStream  (no network)");
		}
		r = ui_menu(title, it, n, &sel, "X Select", 0);
		stir(&sel, sizeof(sel));
		if (r < 0)
			continue;
		if (r < first_action) {
			connect_to(hosts[r].ip);
			continue;
		}
		r -= first_action;
		if (!have_net)
			r += 2;
		if (r == 0) {
			searched = 0;
		} else if (r == 1) {
			u32 address = s_cfg.host ? s_cfg.host : net_address();
			if (ui_edit_ip("Address of the PC", &address))
				connect_to(address);
		} else if (r == 2) {
			test_controllers();
		} else if (r == 3) {
			settings();
			searched = 0;
		} else if (r == 4) {
			ui_message("Credits", "PS2-EmotionStream\n"
				   "Developed by @GabrielNeugebauer\n"
				   "\n"
				   "Uses libmpeg by Eugene Plotnikov and ps2sdk by the ps2dev community.");
		} else {
			return;
		}
	}
}

int main(void)
{
	ee_sema_t sema;
	int have_net;
	u8 mac[6];

	SifInitRpc(0);
	while (!SifIopReset("", 0))
		;
	while (!SifIopSync())
		;
	SifInitRpc(0);
	SifLoadFileInit();
	SifInitIopHeap();
	sbv_patch_enable_lmb();
	sbv_patch_disable_prefix_check();

	ChangeThreadPriority(GetThreadId(), PRIO_DECODE);
	s_rx_memory = memalign(64, RX_SLOTS * RX_SLOT_BYTES);
	if (video_init() < 0 || !s_rx_memory) {
		printf("emotionstream: out of memory\n");
		SleepThread();
	}
	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	s_frame_sema = CreateSema(&sema);
	sema.max_count = 2;
	s_done_sema = CreateSema(&sema);

	pad_init();
	ui_busy("Starting");
	save_init();
	save_load(&s_cfg);
	if (!allowed(s_widths[s_cfg.width], 0)) /* a card from another region */
		s_cfg.width = 0;
	if (!allowed(0, s_heights[s_cfg.height]))
		s_cfg.height = 0;
	video_set_fit(&s_cfg.fit, 0);
	audio_init();
	have_net = net_init(&s_cfg) == 0;
	net_mac(mac);
	stir(mac, sizeof(mac));
	if (have_net)
		s_sock = session_socket();

	main_menu(have_net && s_sock >= 0);

	LoadExecPS2("rom0:OSDSYS", 0, NULL);
	return 0;
}
