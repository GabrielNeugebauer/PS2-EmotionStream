/* One press must arrive as one press, whatever a single wrong reading does. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "steady.h"

#define DOWN 0x40
#define L2 0x100

static struct steady s;
static uint32_t n, ms;

/* `seen`: how many times the same reading is looked at */
static uint16_t reading(uint16_t buttons, int seen)
{
	struct pm_pad p = {.flags = PM_PAD_CONNECTED | PM_PAD_ANALOG, .buttons = buttons, .l2 = buttons & L2 ? 77 : 0};

	n++;
	ms += 10;
	while (seen--) {
		struct pm_pad q = p;

		ms += 2;
		steady_pad(&s, &q, n, ms);
		assert((q.buttons & buttons) == buttons); /* presses are never late */
		assert(!(q.buttons & L2) || q.l2 == 77);
		p.buttons = buttons;
		if (!seen)
			return q.buttons;
	}
	return 0;
}

int main(void)
{
	struct pm_pad none = {0};
	int i, seen;

	for (seen = 1; seen < 4; seen++) {
		uint32_t presses = s.presses, bounces = s.bounces;

		/* stale data right after the press and right after the release */
		assert(!reading(0, seen) && reading(DOWN, seen) == DOWN && reading(0, seen) == DOWN);
		assert(reading(DOWN, seen) == DOWN && reading(DOWN, seen) == DOWN);
		assert(reading(0, seen) == DOWN && reading(DOWN, seen) == DOWN && reading(0, seen) == DOWN);
		assert(!reading(0, seen) && !reading(0, seen));
		assert(s.presses - presses == 1 && s.bounces - bounces == 2);
		/* two real ones, two readings apart */
		reading(DOWN, seen), reading(0, seen), reading(0, seen), reading(DOWN, seen), reading(0, seen);
		assert(!reading(0, seen) && s.presses - presses == 3 && s.bounces - bounces == 2);
		assert(reading(L2, seen) == L2 && reading(0, seen) == L2 && !reading(0, seen));
	}
	/* never held for longer than one reading after the last press */
	for (i = 0; i < 1000000; i++) {
		static uint16_t last;
		uint16_t now = rand() & rand();

		assert(reading(now, 1 + rand() % 3) == (uint16_t)(now | (last & s.out.buttons)));
		assert(!(s.out.buttons & ~(now | last)));
		last = now;
	}
	/* the readings stop right after a release */
	reading(0, 1), reading(0, 1), reading(DOWN, 1);
	assert(reading(0, 15) == DOWN && !reading(0, 1));
	reading(DOWN, 1);
	assert(!reading(0, 25));
	reading(DOWN, 1);
	steady_pad(&s, &none, n, ms);
	assert(!none.buttons); /* unplugged: nothing stays held */
	puts("one press stays one press");
	return 0;
}
