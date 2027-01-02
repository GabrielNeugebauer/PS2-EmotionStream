/* Which arrow keys to keep from games. Portable: tests/testarrows.c uses it too.

   Programs such as Steam press arrow keys when the D-pad is pressed, and a game that
   also reads the controller then sees everything twice. So arrow keys are blocked if a
   program pressed them, not a keyboard, and the controller points the same way or did
   so a moment ago. */
#ifndef PM_ARROWS_H
#define PM_ARROWS_H

#define ARROWS_MS 300 /* that long after the controller, a key may still be because of it */

struct arrows {
	double last[4];   /* when the controller last pointed there: up, down, left, right */
	unsigned blocked; /* keys whose release must not get through either */
};

static inline void arrows_pointing(struct arrows *a, unsigned directions, double now)
{
	int i;

	for (i = 0; i < 4; i++)
		if (directions >> i & 1)
			a->last[i] = now;
}

/* Returns whether to block this event, and 2 if that is a new press. */
static inline int arrows_block(struct arrows *a, int key, int down, int by_program, double now)
{
	unsigned bit = 1u << key;

	if (!by_program)
		return 0;
	if (!down) {
		if (!(a->blocked & bit))
			return 0;
		a->blocked &= ~bit;
		return 1;
	}
	if (now - a->last[key] > ARROWS_MS / 1000.0)
		return 0;
	if (a->blocked & bit)
		return 1;
	a->blocked |= bit;
	return 2;
}

#endif
