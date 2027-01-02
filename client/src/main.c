#include <delaythread.h>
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
#include "steady.h"
#include "version.h"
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
#define SPARE_PICTURES 60 /* see measure_delay() */
#define SPARE_US 2000
#define STRAGGLERS 2
#define NO_PICTURE_MS 10000
#define WAKE_MS 50

extern void *_gp;

static struct config s_cfg;
static struct session s_session;
static u8 *s_rx_memory;
static int s_sock = -1;

/* ---- platform hooks for session.c ---- */

uint32_t plat_ticks(void)
{
	return cpu_ticks();
}

uint32_t plat_ms(void)
{
	/* Not clock(): clock_t has 32 bits here and wraps after 71 minutes. */
	u64 t = GetTimerSystemTime() >> 14;

	/* Divided by kBUSCLK / 1000 = 9 << 14, as a rule without a 64-bit division: this
	   is called for every packet. */
	_Static_assert(kBUSCLK / 1000 == 9 << 14, "another clock");
	return t >> 32 ? (u32)(t / 9) : (u32)t / 9;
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
static volatile int s_quit, s_stats, s_adjust, s_cfg_changed;
static volatile u32 s_decode_us;
static u32 s_input_cycles; /* what input_thread() has cost during this stream */
static struct pm_pad s_pads[2]; /* as last read, for the overlay */
static int s_frame_sema, s_done_sema;
static u8 s_net_stack[16384] __attribute__((aligned(16)));
static u8 s_input_stack[16384] __attribute__((aligned(16)));

static void net_thread(void *arg)
{
	u32 woken = plat_ms();

	(void)arg;
	while (s_running) {
		/* Also without a picture from time to time: stream() has more to
		   watch than that, and the PC may never get one across. */
		if (session_pump(&s_session, 5) || s_session.ended || plat_ms() - woken > WAKE_MS) {
			woken = plat_ms();
			SignalSema(s_frame_sema);
		}
		/* signed: another thread may set it after the time was read */
		if ((s32)(plat_ms() - s_session.last_packet_ms) > CLIENT_TIMEOUT_MS) {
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

void plat_ready(void)
{
	SignalSema(s_frame_sema);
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

#define POLL_US 2000
#define INPUT_MS 20     /* without a change; longer than a picture, or changes would go twice */
#define UNPLUGGED_MS 50

static struct steady s_steady[2];

/* Something to tell over the video for a while. */
static volatile enum { NOTE_NONE, NOTE_DPAD, NOTE_DOUBLED } s_note;
static volatile u32 s_note_end;
static int s_warned; /* once is enough until the console is turned off */

static void note(int what, u32 ms)
{
	s_note_end = plat_ms() + ms;
	s_note = what;
}

/* Nothing pressed, but still plugged in. */
static void release(struct pm_pad pad[2])
{
	int i;

	for (i = 0; i < 2; i++) {
		pad[i].buttons = pad[i].l2 = pad[i].r2 = 0;
		pad[i].lx = pad[i].ly = pad[i].rx = pad[i].ry = 128;
	}
}

static void input_thread(void *arg)
{
	struct pm_pad pad[2], sent[2], good[2];
	u32 sent_ms = 0, read_ms = 0, good_ms[2] = {0, 0};
	u16 before = 0;
	int i;
	int ignore = 0; /* until everything is released, so that no press leaks into the game */

	(void)arg;
	memset(sent, 0, sizeof(sent));
	memset(good, 0, sizeof(good));
	memset(s_steady, 0, sizeof(s_steady));
	s_input_cycles = 0;
	while (s_running) {
		u16 now, fresh;
		u32 edges, start;

		/* The controllers are read at every vertical blank, but the result gets
		   here some time after it. Who looks at the blank itself finds what is a
		   whole picture old, so look often and pass on what is new at once. */
		DelayThread(POLL_US);
		start = cpu_ticks();
		if (!pad_changed() && plat_ms() - read_ms < 16) {
			s_input_cycles += cpu_ticks() - start;
			continue;
		}
		read_ms = plat_ms();
		pad_read(pad);
		for (i = 0; i < 2; i++) {
			if (pad[i].flags & PM_PAD_CONNECTED) {
				good[i] = pad[i];
				good_ms[i] = plat_ms();
			} else if (plat_ms() - good_ms[i] < UNPLUGGED_MS) {
				pad[i] = good[i]; /* only busy for a moment */
			}
			steady_pad(&s_steady[i], &pad[i], pad_reading(i), plat_ms());
		}
		memcpy(s_pads, pad, sizeof(s_pads));
		now = pad[0].buttons;
		fresh = now & ~before;
		before = now;
		edges = pad_edges(pad);

		if (s_adjust) {
			if (!ignore) {
				s_cfg_changed = 1;
				s_adjust = adjust(&s_cfg.fit, edges, now);
			}
			if (ignore && !now)
				ignore = 0;
			else if (!s_adjust)
				ignore = 1;
			release(pad);
		} else if ((now & COMBO) == COMBO) {
			if (fresh && now & PAD_START) {
				s_quit = 1;
				SignalSema(s_frame_sema);
			}
			if (fresh && now & PAD_SQUARE)
				s_stats ^= 1;
			if (fresh && now & PAD_TRIANGLE)
				s_adjust = 1;
			if (fresh && now & PAD_CIRCLE) {
				s_cfg.dpad_keys ^= 1;
				s_cfg_changed = 1;
				note(NOTE_DPAD, 4000);
			}
			ignore = 1;
		}
		if (ignore) {
			if (!now)
				ignore = 0;
			release(pad); /* do not leave anything held on the host */
		}
		for (i = 0; i < 2; i++)
			if (s_cfg.dpad_keys && pad[i].flags & PM_PAD_CONNECTED)
				pad[i].flags |= PM_PAD_ARROWS;
		if (s_session.status.flags & PM_STATUS_DOUBLED && !s_warned) {
			s_warned = 1;
			note(NOTE_DOUBLED, 12000);
		}
		if (memcmp(pad, sent, sizeof(pad)) || plat_ms() - sent_ms >= INPUT_MS) {
			session_input(&s_session, pad, s_decode_us);
			memcpy(sent, pad, sizeof(sent));
			sent_ms = plat_ms();
		}
		pad_rumble(0, s_session.rumble[0], s_session.rumble[1]);
		pad_rumble(1, s_session.rumble[2], s_session.rumble[3]);
		s_input_cycles += cpu_ticks() - start;
	}
	pad_rumble(0, 0, 0);
	pad_rumble(1, 0, 0);
	SignalSema(s_done_sema);
	ExitDeleteThread();
}

/* Returns how many threads were started. */
static int spawn(void (*func)(void *), void *stack, int size, int priority)
{
	ee_thread_t th;
	int id;

	memset(&th, 0, sizeof(th));
	th.func = func;
	th.stack = stack;
	th.stack_size = size;
	th.gp_reg = &_gp;
	th.initial_priority = priority;
	id = CreateThread(&th);
	return id >= 0 && StartThread(id, NULL) >= 0;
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
	} else if ((s32)(plat_ms() - s_session.status_ms) > 1500) {
		/* signed: another thread may set it after the time was read */
		snprintf(LINE(o), "PC: input is not arriving!");
	} else if (st->flags & PM_STATUS_NO_DRIVER && !(st->flags & PM_STATUS_MOUSE(port))) {
		snprintf(LINE(o), "PC: ViGEmBus driver not installed");
	} else if (st->flags & PM_STATUS_BROKEN && !(st->flags & PM_STATUS_MOUSE(port))) {
		snprintf(LINE(o), "PC: cannot create a controller");
	} else {
		o->color[o->n] = COL_TITLE;
		snprintf(LINE(o), "PC got it after %lu ms: %s", UL(s_session.rtt_ms),
			 st->buttons[port] ? pad_names(names, sizeof(names), st->buttons[port]) : "-");
		o->color[o->n] = COL_TITLE;
		snprintf(LINE(o), "PC mode: %s", st->flags & PM_STATUS_MOUSE(port) ? "mouse"
			 : st->flags & PM_STATUS_PAD(port) ? "Xbox controller" : "waiting for a controller");
	}
}

/* Everything measured since the stream began; used by the speed test. */
/* How long the last pictures took, smoothed: from the arrival of the last packet
   until they were visible, and since the newest input that the PC knew of when it
   took them. What the game and the TV add is not in there. */
static u32 s_screen_us, s_input_ms;

struct result {
	u32 ms, frames, shown, lost, bytes;
	u64 decode, wait, motion, draw, first; /* sums over shown frames, in cycles */
	u32 early; /* see video_early */
	u32 begun_early; /* before all of the picture was there */
	u64 starved;     /* waiting for more of it */
	u64 after, flip; /* decoding after the last packet, and for the picture before to become visible */
	u32 worst;
	u64 screen_us, input_ms; /* see measure_delay() */
	u32 delays, inputs;
	u32 receive, packets, input; /* cycles for all packets, and for the controllers */
};

static u32 average_us(u64 cycles, u32 frames)
{
	return frames ? (u32)(cycles / frames / 295) : 0; /* 294.912 MHz */
}

/* Redraws the overlay when it is due. Returns whether there is one. */
static int update_overlay(u32 started, const char *test)
{
	static struct ui_overlay o, shown;
	static u32 stream, drawn, since, bytes, frames, fps, kbps;
	static int visible;
	u32 now = plat_ms(), dt;

	if (stream != started) {
		stream = started;
		since = now;
		bytes = s_session.bytes;
		frames = fps = kbps = visible = 0;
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
	if (now - drawn < (s_adjust ? 100 : test ? 500 : 250)) /* takes a good part of a picture's time */
		return visible;
	drawn = now;

	memset(&o, 0, sizeof(o));
	if (test) {
		snprintf(LINE(&o), "%s", test);
		snprintf(LINE(&o), "Decoding takes %lu.%lu ms", UL(s_decode_us / 1000), UL(s_decode_us / 100 % 10));
		snprintf(LINE(&o), CIRCLE " Cancel");
		o.color[1] = o.color[2] = COL_DIM;
	} else if (s_adjust) {
		const struct video_fit *f = &s_cfg.fit;
		o.color[0] = o.color[1] = COL_TITLE;
		snprintf(LINE(&o), "Size %d%% x %d%%   Position %d, %d", f->w, f->h, f->x, f->y);
		snprintf(LINE(&o), "TV %s   %s", f->tv43 ? "4:3" : "16:9", f->fill ? "Fill the screen" : "Keep proportions");
		snprintf(LINE(&o), "D-pad: size    R1 + D-pad: position");
		snprintf(LINE(&o), SQUARE " TV shape    " TRIANGLE " Fill the screen    " CROSS " Done");
	} else if (s_note && (s32)(s_note_end - now) > 0) {
		o.color[0] = COL_TITLE;
		if (s_note == NOTE_DOUBLED) {
			snprintf(LINE(&o), "Steam, or a program like it, turns the D-pad into");
			snprintf(LINE(&o), "arrow keys. The PC now blocks them, so that");
			snprintf(LINE(&o), "every press counts once.");
			snprintf(LINE(&o), "Want arrow keys instead?  Select + L1 + R1 + " CIRCLE);
			o.color[1] = o.color[2] = COL_TITLE;
		} else {
			snprintf(LINE(&o), "D-pad: %s", s_cfg.dpad_keys ? "arrow keys" : "controller");
			snprintf(LINE(&o), "Select + L1 + R1 + " CIRCLE " changes it");
		}
	} else if (s_stats) {
		snprintf(LINE(&o), "%lu fps    %lu.%lu Mbps    %lu lost", UL(fps), UL(kbps / 1000), UL(kbps / 100 % 10),
			 UL(s_session.rx.lost));
		snprintf(LINE(&o), "Decoding %lu.%lu ms    To screen %lu ms", UL(s_decode_us / 1000 % 1000), UL(s_decode_us / 100 % 10),
			 UL(s_screen_us / 1000 % 1000));
		if (s_input_ms)
			snprintf(LINE(&o), "Input to screen %lu ms", UL(s_input_ms));
		describe_input(&o);
	} else if (now - started < HINT_MS) {
		snprintf(LINE(&o), "Hold Select + L1 + R1 and press:");
		snprintf(LINE(&o), TRIANGLE " Fit the picture to the TV");
		snprintf(LINE(&o), SQUARE " Statistics and input check");
		snprintf(LINE(&o), CIRCLE " D-pad as arrow keys, or not");
		snprintf(LINE(&o), "Start: leave the game");
	}
	if (memcmp(&o, &shown, sizeof(o)) || visible != o.n)
		ui_overlay(&o);
	shown = o;
	visible = o.n;
	return visible;
}

static struct rx_slot *s_last; /* the last picture of a stream with a limit */

/* A picture that finishes just after a vertical blank has to wait for the next
   one. Once that has happened, so do all others after it: each one waits for the
   one before. It gets worse with time because the PC sends slightly more than the
   59.94 pictures a second of the TV. So watch whether, for a while, (nearly) every
   picture could have been shown one blank earlier. Leaving out one makes it so.
   Returns whether to do that. */
static int measure_delay(struct result *res, const struct video_timing *v, u32 first, u32 begun, u32 ready, int input)
{
	static u32 n, tight;
	const u32 period = video_refresh() == 50 ? 20000 : 16683;
	u32 decoded = v->done - v->first - v->waited, work = v->done - begun - v->waited - MPEG_LastTimes()->m_Starved;
	/* At best, decoding begins with the first packets, and the last row follows the last one. */
	u32 best = (s32)(ready + v->first - (first + work)) > 0 ? ready + v->first : first + work;
	s32 spare = v->vsync - best;
	u32 us = (s32)(v->vsync - ready) / TICKS_PER_US + period, ms;
	int late = 0;

	res->after += (s32)(decoded - ready) > 0 ? decoded - ready : 0;
	res->flip += v->waited;
	s_screen_us = s_screen_us ? (s_screen_us * 15 + us) / 16 : us;
	res->screen_us += us;
	if (!res->delays++)
		n = 0;
	if (input) {
		ms = plat_ms() - s_session.input_ms[input % 128] + ((s32)(v->vsync - v->done) / TICKS_PER_US + period) / 1000;
		if (ms < 1000) {
			s_input_ms = s_input_ms ? (s_input_ms * 15 + ms + 8) / 16 : ms;
			res->input_ms += ms;
			res->inputs++;
		}
	}

	if (!n)
		tight = 0;
	tight += spare < SPARE_US * TICKS_PER_US;
	if (++n == SPARE_PICTURES) {
		late = tight <= STRAGGLERS;
		n = 0;
	}
	return late;
}

/* See video_decode(). */
static int arriving(void *arg, int slices, int *waited)
{
	const struct rx_slot *slot = arg;
	u32 since = plat_ms();
	int n;

	while (!(n = rx_arrived(slot, slices))) {
		if (s_quit || s_session.ended)
			return -1;
		if (plat_ms() - since > NO_PICTURE_MS) {
			s_session.ended = 3;
			return -1;
		}
		*waited = 1;
		s_session.rx.want = slices;
		if (!rx_arrived(slot, slices))
			WaitSema(s_frame_sema);
	}
	return n;
}

/* Runs until the stream ends, or for `limit` ms. */
static void stream(struct result *res, u32 limit, const char *test)
{
	int need_key = 0, overlay = 0, late = 0, threads;
	u32 started = plat_ms(), last_frame = started;
	struct net_times before, after;

	memset(res, 0, sizeof(*res));
	s_last = NULL;
	s_running = 1;
	s_quit = s_adjust = s_cfg_changed = s_note = 0;
	s_decode_us = s_screen_us = s_input_ms = 0;
	video_present(0, 0, NULL);
	audio_start();
	net_hold(1);
	net_times(&before);
	res->early = video_early;
	threads = spawn(net_thread, s_net_stack, sizeof(s_net_stack), PRIO_NET);
	threads += spawn(input_thread, s_input_stack, sizeof(s_input_stack), PRIO_INPUT);

	while (threads == 2 && !s_quit && !s_session.ended && (!limit || plat_ms() - started < limit + 200)) {
		struct rx_slot *slot;
		int show, ok, input, given_up;
		u32 t, first, begun, ready;

		net_break(); /* what came in the meantime may be newer */
		slot = session_take(&s_session);
		if (test && s_pads[0].buttons & PAD_CIRCLE)
			s_quit = 1;
		if (!slot) {
			if (plat_ms() - last_frame > NO_PICTURE_MS)
				s_session.ended = 3;
			else
				WaitSema(s_frame_sema);
			continue;
		}
		last_frame = plat_ms();
		if (need_key && !slot->key) {
			rx_release(slot);
			continue;
		}
		/* When behind, skip showing frames to catch up. */
		show = !late && rx_ready(&s_session.rx) < 2;
		late = 0;
		input = slot->input;
		begun = plat_ticks();
		ok = video_decode(slot->data, slot->size, show, arriving, slot);
		given_up = slot->given_up;
		first = slot->first_at;
		ready = slot->ready_at;
		if (!ready) /* the last packet came this very moment */
			ready = plat_ticks();
		if (ok && limit && plat_ms() - started >= limit)
			s_last = slot; /* keep it, see decode_alone() */
		else
			rx_release(slot);
		need_key = !ok;
		if (!ok) {
			if (!given_up) /* rx.c knows, and may have a keyframe already */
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
			res->starved += m->m_Starved;
			res->begun_early += (s32)(ready - begun) > 0;
			if (t > res->worst)
				res->worst = t;
		}
		overlay = update_overlay(started, test);
		video_set_fit(&s_cfg.fit, s_session.aspect);
		if (show) {
			struct video_timing timing;

			video_present(1, overlay, &timing);
			res->draw += timing.draw;
			res->first += timing.first;
			late = measure_delay(res, &timing, first, begun, ready, input);
		}
		if (s_last)
			break;
	}
	res->ms = plat_ms() - started;
	res->lost = s_session.rx.lost;
	res->bytes = s_session.bytes;

	s_running = 0;
	while (threads--)
		WaitSema(s_done_sema);
	net_hold(0);
	net_times(&after);
	res->early = video_early - res->early;
	res->receive = after.cycles - before.cycles;
	res->packets = after.packets - before.packets;
	res->input = s_input_cycles;
	audio_stop();
	video_present(0, 0, NULL);
	if (test)
		return;
	if (!s_session.ended && res->delays) {
		char text[108];
		u32 decode, used, total;

		session_report(&s_session, "version " PM_APP_VERSION);
		snprintf(text, sizeof(text), "D-pad: pressed %lu times, %lu false releases held back",
			 UL(s_steady[0].presses + s_steady[1].presses), UL(s_steady[0].bounces + s_steady[1].bounces));
		session_report(&s_session, text);
		snprintf(text, sizeof(text), "delay: picture to screen %lu.%lu ms, input to screen %lu ms, shown %lu of %lu",
			 UL(res->screen_us / res->delays / 1000), UL(res->screen_us / res->delays / 100 % 10),
			 UL(res->inputs ? res->input_ms / res->inputs : 0), UL(res->shown), UL(res->frames));
		session_report(&s_session, text);
		snprintf(text, sizeof(text), "drawing: %lu us, may be shown after %lu us, %lu of %lu were shown before the end",
			 UL(average_us(res->draw, res->shown)), UL(average_us(res->first, res->shown)), UL(res->early), UL(res->shown));
		session_report(&s_session, text);
		decode = average_us(res->decode, res->shown);
		used = average_us(res->after, res->shown) + average_us(res->flip, res->shown) + average_us(res->first, res->shown);
		total = res->screen_us / res->delays;
		snprintf(text, sizeof(text), "decoding %lu, of that in the delay %lu, screen before %lu, drawing %lu, rest and TV %lu us",
			 UL(decode), UL(average_us(res->after, res->shown)), UL(average_us(res->flip, res->shown)),
			 UL(average_us(res->first, res->shown)), UL(total > used ? total - used : 0));
		session_report(&s_session, text);
		snprintf(text, sizeof(text), "%lu of %lu were begun while they arrived, and waited %lu us for more",
			 UL(res->begun_early), UL(res->shown), UL(average_us(res->starved, res->shown)));
		session_report(&s_session, text);
	}
	if (s_session.ended != 1)
		session_stop(&s_session); /* it may still be sending, even if nothing gets here */
	if (s_session.ended == 3)
		ui_message("No picture", "The PC answers, but no picture has arrived for ten seconds. The network may be too slow for this resolution.");
	else if (s_session.ended == 2)
		ui_message("Connection lost", "Nothing has been received from the PC for five seconds.");
	else if (s_session.ended)
		ui_message("Stream ended", "The PC ended the stream.");
}

/* ---- menus ---- */

/* By how much work they are. Most are 16:9 with square pixels. 960x544 is
   what the screen has in 1080i. */
static const struct {
	u16 w, h;
} s_sizes[] = {{512, 288}, {640, 368}, {704, 400}, {768, 432}, {848, 480}, {960, 544}};
#define NSIZES (int)(sizeof(s_sizes) / sizeof(s_sizes[0]))
#define SAFE_SIZE 1 /* until the speed test has run */
#define SD_SIZE 4

static int fits(int size)
{
	return video_fits(s_sizes[size].w, s_sizes[size].h);
}

static int frame_rate(int slow)
{
	return slow ? video_refresh() / 2 : video_refresh();
}

/* What the speed test found, or less: more than the 704x480 of the standard signal
   does not look better there, as the bits have to do for more pixels. */
static int automatic_size(int slow)
{
	int best = slow ? s_cfg.best_slow : s_cfg.best_fast;

	best = best ? best - 1 : SAFE_SIZE;
	return s_cfg.screen != VIDEO_1080I && best > SD_SIZE ? SD_SIZE : best;
}

/* The size to use, as an index. */
static int current_size(void)
{
	int size = s_cfg.size ? s_cfg.size - 1 : automatic_size(s_cfg.slow);

	while (size && !fits(size)) /* chosen with another screen mode */
		size--;
	return size;
}

/* 200 bits for every macroblock look good; the network has its limits. */
static int auto_kbps(int size, int fps)
{
	return clamp(s_sizes[size].w * s_sizes[size].h / 256 * fps / 5, 3000, 14000);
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
	u32 pin;
};

static int show_pin(void *arg)
{
	const struct pin_wait *w = arg;
	char pin[12];
	int y, middle;

	snprintf(pin, sizeof(pin), "%03lu %03lu", UL(w->pin / 1000), UL(w->pin % 1000));
	ui_begin("Pair with this PC");
	y = ui_top + 20;
	middle = (ui_left + ui_right) / 2;
	ui_panel(ui_left, y, ui_right - ui_left, 200);
	ui_font_text(&font_big, middle - ui_width(&font_big, pin) / 2, y + 28, COL_TITLE, pin);
	ui_text(middle - ui_width(&font_body, "Type this PIN on the PC,") / 2, y + 122, COL_TEXT, "Type this PIN on the PC,");
	ui_text(middle - ui_width(&font_body, "in the window of PS2-EmotionStream.") / 2, y + 147, COL_TEXT, "in the window of PS2-EmotionStream.");
	ui_end(CIRCLE " Cancel");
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

static void stream_settings(struct stream_config *cfg, int app, int size, int fps)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->width = s_sizes[size].w;
	cfg->height = s_sizes[size].h;
	cfg->fps = fps;
	cfg->kbps = s_cfg.kbps ? s_cfg.kbps : auto_kbps(size, fps);
	cfg->audio = s_cfg.audio;
	cfg->wide = !s_cfg.fit.tv43; /* only matters to hosts that do not know PM_START_FIT */
	cfg->app = app;
	cfg->flags = PM_START_FIT;
}

/* ---- speed test ---- */

#define STEP_MS 3500

static struct step {
	int size, fps, kbps, ok;
	u32 us, lost, frames;
	char details[2][128]; /* the report takes 107 of them */
} s_steps[8];
static int s_nsteps;

/* Decodes the last picture again and again while nothing arrives. The difference
   to stream() is what the network costs. With `draw` it is also shown, so that the
   GS and the decoder get in each other's way as usual. */
static void decode_alone(struct result *res, int draw)
{
	int i;

	memset(res, 0, sizeof(*res));
	if (!s_last)
		return;
	for (i = 0; i < 8 && video_decode(s_last->data, s_last->size, draw, NULL, NULL); i++) {
		const MPEGTimes *m = MPEG_LastTimes();

		if (draw)
			video_present(1, 1, NULL);
		if (!i) /* nothing was drawn during the first one */
			continue;
		res->shown++;
		res->decode += m->m_Total;
		res->wait += m->m_Wait;
		res->motion += m->m_Motion;
	}
}

/* The average time for a picture, and in brackets: waiting for the IPU, motion
   compensation, and the rest. */
static const char *times_text(char *out, int size, const struct result *r)
{
	snprintf(out, size, "%lu (%lu %lu %lu)", UL(average_us(r->decode, r->shown)), UL(average_us(r->wait, r->shown)),
		 UL(average_us(r->motion, r->shown)), UL(average_us(r->decode - r->wait - r->motion, r->shown)));
	return out;
}

/* Streams the test picture for a moment. Returns whether this is good enough to
   play with, or -1 if it did not work out. `challenge` is used up and renewed. */
static int measure(u32 ip, struct pm_challenge *challenge, int size, int slow)
{
	struct step *t = &s_steps[s_nsteps];
	struct stream_config cfg;
	struct result res, alone;
	const MPEGTopCheck *top = MPEG_TopCheck();
	char text[108], times[40], more[40];
	u32 wanted;
	int r;

	stream_settings(&cfg, 0, size, frame_rate(slow));
	cfg.kbps = auto_kbps(size, cfg.fps);
	cfg.flags |= PM_START_TEST;
	r = session_start(&s_session, s_sock, ip, s_cfg.key, challenge, &cfg, s_rx_memory, ui_busy, "Finding the best picture");
	if (r != SESSION_OK) {
		if (r != SESSION_CANCELLED)
			ui_message("Speed test", error_text(r));
		return -1;
	}
	snprintf(text, sizeof(text), "Finding the best picture: %dx%d, %d fps", cfg.width, cfg.height, cfg.fps);
	stream(&res, STEP_MS, text);
	if (s_session.ended) {
		session_stop(&s_session);
		ui_message("Speed test", "The connection to the PC was lost.");
		return -1;
	}

	t->size = size;
	t->fps = cfg.fps;
	t->kbps = cfg.kbps;
	t->us = average_us(res.decode, res.shown);
	t->lost = res.lost;
	t->frames = res.frames;
	/* Nearly every picture has to be shown in time; that is what counts. Besides, a
	   little time to spare, and nothing lost. Starting takes a moment. On a console,
	   14.6 of 16.7 ms were enough for 202 of 203, and 15.4 only for 153 of 204. */
	wanted = cfg.fps * (res.ms - 700) / 1000;
	t->ok = res.shown > wanted * 9 / 10 && res.shown * 100 >= res.frames * 97 && t->us * cfg.fps < 900000 && t->lost < 3;

	snprintf(text, sizeof(text), "%dx%d@%d %dk: %lu.%lu ms, max %lu, %lu/%lu, lost %lu: %s",
		 cfg.width, cfg.height, cfg.fps, cfg.kbps, UL(t->us / 1000), UL(t->us / 100 % 10),
		 UL(res.worst), UL(res.shown), UL(res.frames), UL(t->lost), t->ok ? "good" : "too much");
	session_report(&s_session, text);
	session_stop(&s_session);
	if (s_quit)
		return -1;
	DelayThread(100000); /* for what is still on its way */
	decode_alone(&alone, 0);
	snprintf(t->details[0], sizeof(t->details[0]), "%dx%d@%d: %s, alone %s, GS %lu, %lu/%lu, lost %lu: %s",
		 cfg.width, cfg.height, cfg.fps, times_text(more, sizeof(more), &res), times_text(times, sizeof(times), &alone),
		 UL(average_us(res.draw, res.shown)), UL(res.shown), UL(res.frames), UL(t->lost), t->ok ? "good" : "too much");
	decode_alone(&alone, 1);
	video_present(0, 1, NULL); /* the same movement again and again has spoilt the picture */
	times_text(times, sizeof(times), &alone);
	MPEG_SkipMotion(1);
	decode_alone(&alone, 0);
	MPEG_SkipMotion(0);
	snprintf(t->details[1], sizeof(t->details[1]), "%dx%d@%d: drawing %s, no motion %lu, %lu packets %lu, input %lu, top%s %lu/%lu/%lu/%lu",
		 cfg.width, cfg.height, cfg.fps, times, UL(average_us(alone.decode, alone.shown)),
		 UL(res.frames ? res.packets / res.frames : 0), UL(average_us(res.receive, res.frames)),
		 UL(average_us(res.input, res.frames)), top->m_fTrusted ? "" : "!", UL(top->m_Early), UL(top->m_Wrong),
		 UL(top->m_Stale), UL(top->m_Late));
	s_nsteps++;
	r = session_hello(s_sock, ip, s_cfg.key, challenge, ui_busy, "Finding the best picture");
	return r == SESSION_OK ? t->ok : -1;
}

/* A report needs a stream, and the details are only known when it is over. So
   they all go along with another, very short one. */
static int send_details(u32 ip, struct pm_challenge *challenge)
{
	struct stream_config cfg;
	int i;

	stream_settings(&cfg, 0, 0, frame_rate(1));
	cfg.kbps = auto_kbps(0, cfg.fps);
	cfg.audio = 0;
	cfg.flags |= PM_START_TEST;
	if (session_start(&s_session, s_sock, ip, s_cfg.key, challenge, &cfg, s_rx_memory, ui_busy, "Finishing") == SESSION_OK) {
		session_report(&s_session, "version " PM_APP_VERSION);
		for (i = 0; i < 2 * s_nsteps; i++)
			session_report(&s_session, s_steps[i / 2].details[i % 2]);
		session_stop(&s_session);
	}
	return session_hello(s_sock, ip, s_cfg.key, challenge, ui_busy, "Finishing") == SESSION_OK;
}

/* Finds the largest size above `known` that works, by halving the range.
   Returns -1 if none does, and -2 if the test was stopped. */
static int search(u32 ip, struct pm_challenge *challenge, int slow, int known)
{
	int high = NSIZES - 1;

	while (high > known) {
		int middle = (known + high + 1) / 2, ok = fits(middle) ? measure(ip, challenge, middle, slow) : 0;
		if (ok < 0)
			return -2;
		if (ok)
			known = middle;
		else
			high = middle - 1;
	}
	return known;
}

/* Measures what console and network can do, and sets everything accordingly.
   Returns whether `challenge` can still be used. */
static int speed_test(u32 ip, struct pm_challenge *challenge)
{
	int fast, slow, i, usable;

	s_nsteps = 0;
	fast = search(ip, challenge, 0, -1);
	if (fast == -2)
		return 0;
	/* What works at the full rate also does at half of it. */
	slow = search(ip, challenge, 1, fast);
	if (slow == -2)
		return 0;

	s_cfg.best_fast = fast < 0 ? 1 : fast + 1;
	s_cfg.best_slow = slow < 0 ? 1 : slow + 1;
	s_cfg.slow = fast < SAFE_SIZE; /* smooth, unless it would be very coarse */
	s_cfg.size = s_cfg.kbps = 0;
	usable = send_details(ip, challenge);

	pad_pressed();
	do {
		int x = ui_left + 20, y = ui_top + 10;

		ui_begin("Best picture");
		ui_panel(ui_left, ui_top, ui_right - ui_left, s_nsteps * 27 + 20);
		for (i = 0; i < s_nsteps; i++, y += 27) {
			const struct step *t = &s_steps[i];
			enum color color = t->ok ? COL_TEXT : COL_DIM;

			ui_text(x, y, color, "%dx%d", s_sizes[t->size].w, s_sizes[t->size].h);
			ui_text(x + 110, y, color, "%d fps", t->fps);
			ui_text(x + 205, y, color, "%d Mbps", t->kbps / 1000);
			ui_text(x + 320, y, color, "%lu.%lu ms", UL(t->us / 1000), UL(t->us / 100 % 10));
			ui_text(x + 430, y, t->ok ? COL_GOOD : COL_BAD, t->ok ? "Good" : t->lost > 2 || !t->frames ? "Network too slow" : "Too slow");
		}
		y += 28;
		ui_panel(ui_left, y - 8, ui_right - ui_left, 102);
		for (i = 0; i < 2; i++, y += 27) {
			int best = i ? slow : fast, size = automatic_size(i);

			ui_text(x, y + 2, i == s_cfg.slow ? COL_TEXT : COL_DIM, "%d fps", frame_rate(i));
			ui_text(x + 110, y + 2, i == s_cfg.slow ? COL_TEXT : COL_DIM, "%dx%d", s_sizes[size].w, s_sizes[size].h);
			if (best < 0)
				ui_text(x + 205, y + 2, COL_BAD, "Not smooth");
			else if (i == s_cfg.slow)
				ui_text(x + 205, y + 2, COL_GOOD, "In use");
		}
		ui_text(x, y + 4, COL_DIM, "Settings > Frame rate switches between the two.");
		ui_end(CROSS " OK");
		WaitSema(video_vsync_sema);
	} while (!(pad_pressed() & (PAD_CROSS | PAD_CIRCLE)));
	save();
	return usable;
}

static void connect_to(u32 ip)
{
	static struct pm_challenge challenge;
	static struct ui_item items[PM_MAX_APPS + 1];
	struct stream_config cfg;
	struct result res;
	int r, i, sel = 0, tested = s_cfg.best_slow;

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
		strcpy(items[i].label, "Find the best picture");
		strcpy(items[i].value, "30 seconds");
		items[i].gap = 1;
		r = ui_menu("Choose what to play", items, challenge.napps + 1, &sel, CROSS " Start    " CIRCLE " Back", 0);
		if (r == UI_BACK)
			return;
		if (r < 0)
			continue;

		if (r == challenge.napps) {
			speed_test(ip, &challenge);
		} else {
			/* The first time, find out what is possible before anything else. */
			if (!tested && !s_cfg.size) {
				tested = 1;
				if (!speed_test(ip, &challenge) &&
				    session_hello(s_sock, ip, s_cfg.key, &challenge, ui_busy, "Reconnecting") != SESSION_OK)
					return;
			}
			stream_settings(&cfg, sel, current_size(), frame_rate(s_cfg.slow));
			r = session_start(&s_session, s_sock, ip, s_cfg.key, &challenge, &cfg, s_rx_memory, ui_busy, "Starting the stream");
			if (r == SESSION_OK) {
				stream(&res, 0, NULL);
				if (s_cfg_changed)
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
	int i, held = 0, x, y, width;

	while (held < 40) {
		pad_read(p);
		held = p[0].buttons & PAD_CIRCLE || p[1].buttons & PAD_CIRCLE ? held + 1 : 0;
		ui_begin("Test controllers");
		width = (ui_right - ui_left - 16) / 2;
		for (i = 0; i < 2; i++) {
			x = ui_left + i * (width + 16);
			y = ui_top;
			ui_panel(x, y, width, 268);
			x += 20;
			ui_text(x, y + 12, COL_TITLE, "Controller %d", i + 1);
			if (!(p[i].flags & PM_PAD_CONNECTED)) {
				ui_text(x, y + 38, COL_DIM, "Nothing connected");
				continue;
			}
			ui_text(x, y + 38, COL_DIM, p[i].flags & PM_PAD_ANALOG ? "Analog" : "Digital");
			if (p[i].flags & PM_PAD_ANALOG) {
				ui_stick(x + 42, y + 114, 42, p[i].lx, p[i].ly);
				ui_stick(x + 144, y + 114, 42, p[i].rx, p[i].ry);
				ui_text(x, y + 164, COL_DIM, "L2");
				ui_bar(x + 30, y + 172, width - 70, 10, p[i].l2, 255);
				ui_text(x, y + 188, COL_DIM, "R2");
				ui_bar(x + 30, y + 196, width - 70, 10, p[i].r2, 255);
			}
			ui_wrapped(x, y + 214, width - 36, COL_TEXT, pad_names(names, sizeof(names), p[i].buttons));
			pad_rumble(i, !!(p[i].buttons & PAD_L2), p[i].buttons & PAD_R2 ? (p[i].r2 ? p[i].r2 : 255) : 0);
		}
		ui_end("L2 / R2: rumble    Hold " CIRCLE " Back");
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

static const char *signal_name(void)
{
	return s_cfg.screen == VIDEO_1080I ? "1080i" : video_refresh() == 50 ? "576i" : "480i";
}

/* Keeps 1080i only if somebody can see it: most cables cannot carry it. */
static void try_1080i(void)
{
	video_set_mode(VIDEO_1080I);
	s_cfg.screen = VIDEO_1080I;
	if (!ui_confirm("1080i", "Can you see this properly?\n\nWithout an answer, the picture goes back to the standard signal.", 15)) {
		video_set_mode(VIDEO_SD);
		s_cfg.screen = VIDEO_SD;
	}
}

static void change_signal(void)
{
	if (s_cfg.screen == VIDEO_1080I) {
		video_set_mode(VIDEO_SD);
		s_cfg.screen = VIDEO_SD;
	} else {
		try_1080i();
	}
}

static void settings(void)
{
	static const int rates[] = {0, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 10000, 12000, 15000};
	const int nrates = sizeof(rates) / sizeof(rates[0]);
	struct ui_item it[11];
	int sel = 0, r, step, i;

	for (;;) {
		int size = current_size(), kbps = s_cfg.kbps ? s_cfg.kbps : auto_kbps(size, frame_rate(s_cfg.slow));

		memset(it, 0, sizeof(it));
		strcpy(it[0].label, "Resolution");
		snprintf(it[0].value, sizeof(it[0].value), s_cfg.size ? "%dx%d" : "Automatic: %dx%d", s_sizes[size].w, s_sizes[size].h);
		strcpy(it[1].label, "Frame rate");
		snprintf(it[1].value, sizeof(it[1].value), "%d", frame_rate(s_cfg.slow));
		strcpy(it[2].label, "Bit rate");
		snprintf(it[2].value, sizeof(it[2].value), "%s%d.%d Mbps", s_cfg.kbps ? "" : "Automatic: ", kbps / 1000, kbps / 100 % 10);
		strcpy(it[3].label, "Signal to the TV");
		strcpy(it[3].value, signal_name());
		strcpy(it[4].label, "TV shape");
		strcpy(it[4].value, s_cfg.fit.tv43 ? "4:3" : "16:9");
		strcpy(it[5].label, "Sound");
		strcpy(it[5].value, s_cfg.audio ? "On" : "Off");
		strcpy(it[6].label, "Picture");
		strcpy(it[6].value, s_cfg.fit.fill ? "Fill the screen" : "Keep proportions");
		strcpy(it[7].label, "D-pad");
		strcpy(it[7].value, s_cfg.dpad_keys ? "Arrow keys" : "Controller");
		strcpy(it[8].label, "Get address automatically");
		strcpy(it[8].value, s_cfg.dhcp ? "Yes" : "No");
		strcpy(it[9].label, "Own address");
		ip_text(it[9].value, sizeof(it[9].value), s_cfg.ip);
		strcpy(it[10].label, "Netmask");
		ip_text(it[10].value, sizeof(it[10].value), s_cfg.netmask);

		for (i = 0; i < 9; i++)
			it[i].adjust = 1;
		r = ui_menu("Settings", it, s_cfg.dhcp ? 9 : 11, &sel, "Left / Right: change    " CIRCLE " Save", 0);
		if (r == UI_BACK)
			break;
		step = r == UI_LEFT ? -1 : 1;
		switch (sel) {
		case 0:
			do
				s_cfg.size = cycle(s_cfg.size, step, NSIZES + 1);
			while (s_cfg.size && !fits(s_cfg.size - 1));
			break;
		case 1:
			s_cfg.slow ^= 1;
			break;
		case 2: /* the first one is 0 */
			for (i = 0; i < nrates - 1 && rates[i] < s_cfg.kbps; i++)
				;
			s_cfg.kbps = rates[cycle(i, step, nrates)];
			break;
		case 3:
			change_signal();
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
			s_cfg.dpad_keys ^= 1;
			break;
		case 8:
			s_cfg.dhcp ^= 1;
			break;
		case 9:
			ui_edit_ip("Own address", &s_cfg.ip);
			break;
		case 10:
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

		const char *text = net_link_up() ? "Waiting for a network address" : "Waiting for the network cable";

		for (i = 0; i < 12; i++) {
			if (ui_busy((void *)text))
				return 0;
			WaitSema(video_vsync_sema);
		}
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
		char ip[16];

		if (have_net && !searched) {
			if (wait_for_network()) {
				nhosts = session_discover(s_sock, hosts, 8, 1000, ui_busy, "Looking for PCs");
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
			it[n].gap = n > 0;
			strcpy(it[n++].label, nhosts ? "Search again" : "No PC found. Search again");
			strcpy(it[n++].label, "Enter an address");
		}
		it[n].gap = n > 0;
		strcpy(it[n++].label, "Test controllers");
		strcpy(it[n++].label, "Settings");
		strcpy(it[n++].label, "Credits");
		strcpy(it[n++].label, "Exit");

		if (have_net) {
			ip_text(ip, sizeof(ip), net_address());
			ui_status(ip, COL_GOOD);
		} else {
			ui_status("No network", COL_BAD);
		}
		r = ui_menu(NULL, it, n, &sel, CROSS " Select", 0);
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
			ui_message("Credits", "PS2-EmotionStream " PM_APP_VERSION "\n"
				   "Developed by @GabrielNeugebauer\n"
				   "\n"
				   "Uses libmpeg by Eugene Plotnikov, ps2sdk by the ps2dev community, and the font Fira Sans.");
		} else {
			return;
		}
	}
}

int main(void)
{
	ee_sema_t sema;
	int have_net, i;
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
	pad_init();
	save_init();
	save_load(&s_cfg);
	/* The same way out of an invisible picture as in OPL. */
	for (i = 0; i < 40; i++) {
		struct pm_pad p[2];

		pad_read(p);
		if (((p[0].buttons | p[1].buttons) & (PAD_TRIANGLE | PAD_CROSS)) == (PAD_TRIANGLE | PAD_CROSS))
			s_cfg.screen = VIDEO_SD;
		DelayThread(16000);
	}

	s_rx_memory = memalign(64, RX_SLOTS * RX_SLOT_BYTES);
	if (s_rx_memory)
		SyncDCache(s_rx_memory, s_rx_memory + RX_SLOTS * RX_SLOT_BYTES);
	if (video_init(s_cfg.screen == VIDEO_SD ? VIDEO_SD : VIDEO_1080I) < 0 || !s_rx_memory) {
		printf("emotionstream: out of memory\n");
		SleepThread();
	}
	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	MPEG_SetBreak(net_break, NET_BREAK_US * TICKS_PER_US);
	s_frame_sema = CreateSema(&sema);
	sema.max_count = 2;
	s_done_sema = CreateSema(&sema);

	video_set_fit(&s_cfg.fit, 0);
	if (!s_cfg.screen)
		try_1080i();
	ui_busy("Starting");
	audio_init();
	have_net = net_init(&s_cfg) == 0;
	net_mac(mac);
	stir(mac, sizeof(mac));
	if (have_net)
		s_sock = session_socket();

	main_menu(have_net && s_sock >= 0 && net_listen(s_sock) >= 0);

	LoadExecPS2("rom0:OSDSYS", 0, NULL);
	return 0;
}
