#include "pad.h"

#include <kernel.h>
#include <loadfile.h>
#include <stdio.h>
#include <string.h>

#include "session.h"

/* Turning on analog mode, pressure and rumble takes several slow commands.
   They are sent one per pad_read() so that nothing ever has to wait. */
enum { ABSENT, SET_MODE, SET_PRESSURE, SET_MOTORS, DONE };

static struct {
	u8 buf[256] __attribute__((aligned(64)));
	int setup;
	u8 small, large;
	u32 reading;
} s_pad[2];

int pad_init(void)
{
	int i;

	if (SifLoadModule("rom0:SIO2MAN", 0, NULL) < 0 || SifLoadModule("rom0:PADMAN", 0, NULL) < 0)
		return -1;
	padInit(0);
	for (i = 0; i < 2; i++)
		padPortOpen(i, 0, s_pad[i].buf);
	return 0;
}

static void configure(int port)
{
	static const char align[6] = {0, 1, 0xff, 0xff, 0xff, 0xff};
	int i, n;

	if (padGetReqState(port, 0) == PAD_RSTAT_BUSY)
		return;
	switch (s_pad[port].setup) {
	case ABSENT:
		s_pad[port].setup = SET_MODE;
		break;
	case SET_MODE:
		n = padInfoMode(port, 0, PAD_MODETABLE, -1);
		for (i = 0; i < n && padInfoMode(port, 0, PAD_MODETABLE, i) != PAD_TYPE_DUALSHOCK; i++)
			;
		if (n <= 0 || i == n) { /* a digital pad: nothing to set up */
			s_pad[port].setup = DONE;
			break;
		}
		padSetMainMode(port, 0, PAD_MMODE_DUALSHOCK, PAD_MMODE_LOCK);
		s_pad[port].setup = SET_PRESSURE;
		break;
	case SET_PRESSURE:
		if (padInfoPressMode(port, 0))
			padEnterPressMode(port, 0);
		s_pad[port].setup = SET_MOTORS;
		break;
	case SET_MOTORS:
		if (padInfoAct(port, 0, -1, 0) > 0)
			padSetActAlign(port, 0, align);
		s_pad[port].small = s_pad[port].large = 0;
		s_pad[port].setup = DONE;
		break;
	}
}

/* PADMAN of rom0: writes the state of a controller to both halves of the first 128
   bytes in turns, and each begins with a counter. */
static u32 count(int port)
{
	const volatile u32 *buf = UNCACHED_SEG(s_pad[port].buf);

	return buf[0] + buf[16];
}

u32 pad_reading(int port)
{
	return s_pad[port].reading;
}

int pad_changed(void)
{
	static u32 seen;
	u32 sum = count(0) + count(1);

	if (sum == seen)
		return 0;
	seen = sum;
	return 1;
}

void pad_read(struct pm_pad out[2])
{
	struct padButtonStatus st;
	int i, state, ok, tries;

	memset(out, 0, 2 * sizeof(*out));
	for (i = 0; i < 2; i++) {
		state = padGetState(i, 0);
		if (state == PAD_STATE_DISCONN) {
			s_pad[i].setup = ABSENT;
			continue;
		}
		if (state == PAD_STATE_STABLE || state == PAD_STATE_FINDCTP1) {
			if (s_pad[i].setup != DONE)
				configure(i);
		}
		tries = 0;
		do { /* again if it was replaced meanwhile */
			s_pad[i].reading = count(i);
			ok = padRead(i, 0, &st) && !st.ok;
		} while (s_pad[i].reading != count(i) && ++tries < 3);
		if (!ok)
			continue;
		out[i].flags = PM_PAD_CONNECTED;
		out[i].buttons = 0xffff ^ st.btns;
		if (st.mode >> 4 == PAD_TYPE_DUALSHOCK || st.mode >> 4 == PAD_TYPE_ANALOG) {
			out[i].flags |= PM_PAD_ANALOG;
			out[i].lx = st.ljoy_h;
			out[i].ly = st.ljoy_v;
			out[i].rx = st.rjoy_h;
			out[i].ry = st.rjoy_v;
			/* Meaningless while the button is up, or without pressure mode. */
			out[i].l2 = out[i].buttons & PAD_L2 ? st.l2_p : 0;
			out[i].r2 = out[i].buttons & PAD_R2 ? st.r2_p : 0;
		}
	}
}

void pad_rumble(int port, u8 small, u8 large)
{
	char act[6] = {small ? 1 : 0, large, 0, 0, 0, 0};

	if (s_pad[port].setup != DONE || (s_pad[port].small == small && s_pad[port].large == large))
		return;
	if (padSetActDirect(port, 0, act)) {
		s_pad[port].small = small;
		s_pad[port].large = large;
	}
}

char *pad_names(char *out, int size, u16 buttons)
{
	static const char *const names[16] = {"Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
					      "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
	int i, n = 0;

	out[0] = 0;
	for (i = 0; i < 16 && n < size; i++)
		if (buttons >> i & 1)
			n += snprintf(out + n, size - n, "%s%s", n ? " " : "", names[i]);
	return out;
}

u32 pad_pressed(void)
{
	struct pm_pad p[2];

	pad_read(p);
	return pad_edges(p);
}

u32 pad_edges(const struct pm_pad p[2])
{
	static u32 held, since;
	u32 now = 0, fresh;
	int i;

	for (i = 0; i < 2; i++) {
		now |= p[i].buttons;
		if (p[i].flags & PM_PAD_ANALOG)
			now |= (p[i].lx < 40 ? PAD_LEFT : 0) | (p[i].lx > 215 ? PAD_RIGHT : 0) |
			       (p[i].ly < 40 ? PAD_UP : 0) | (p[i].ly > 215 ? PAD_DOWN : 0);
	}
	fresh = now & ~held;
	if (now != held) {
		since = plat_ms();
	} else if (plat_ms() - since > 400) {
		since += 70;
		fresh = now & (PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT);
	}
	held = now;
	return fresh;
}
