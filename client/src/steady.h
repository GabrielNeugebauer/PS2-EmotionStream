/* Keeps one press of a button from becoming two. Portable: the tests use it too. */
#ifndef PM_STEADY_H
#define PM_STEADY_H

#include <string.h>

#include "proto.h"

#define STEADY_MS 40 /* longer than a reading; nothing stays held if there are no more of them */
#define STEADY_DPAD 0x00f0 /* Up, Right, Down, Left */

struct steady {
	struct pm_pad out;
	uint32_t reading, gone_ms;
	uint16_t gone;             /* released in the last reading, and not yet passed on */
	uint32_t presses, bounces; /* of the D-pad: passed on, and false releases held back */
};

static inline uint32_t steady_count(uint16_t buttons)
{
	return __builtin_popcount(buttons & STEADY_DPAD);
}

/* A worn contact, or a reading that is replaced while it is taken, looks as if the
   button was released for a moment. So a press counts at once, but a release only when
   the controller's next reading agrees. `reading` is different for every reading. */
static inline void steady_pad(struct steady *s, struct pm_pad *pad, uint32_t reading, uint32_t ms)
{
	uint16_t held = s->out.buttons, now = pad->buttons, keep;

	if (!(pad->flags & PM_PAD_CONNECTED)) {
		s->gone = 0;
	} else {
		if (reading == s->reading) {
			keep = ms - s->gone_ms < STEADY_MS ? s->gone & ~now : 0;
		} else {
			s->bounces += steady_count(s->gone & now);
			keep = held & ~now & ~s->gone;
			s->gone_ms = ms;
		}
		s->gone = keep;
		pad->buttons |= keep;
		if (keep & 1 << 8)
			pad->l2 = s->out.l2;
		if (keep & 1 << 9)
			pad->r2 = s->out.r2;
	}
	s->presses += steady_count(pad->buttons & ~held);
	s->reading = reading;
	s->out = *pad;
}

#endif
