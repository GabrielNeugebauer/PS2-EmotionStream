/* When the console asks for packets again. It takes them out of the network adapter only
   now and then while it decodes, and what waits there is not lost. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "rx.c"

#define FRAGS 30
#define FRAMES 2000
#define LINE 20000 /* packets on their way or in the adapter */

uint32_t plat_ticks(void)
{
	return 0;
}

static struct {
	double at; /* when it arrives, in ms */
	int frame, frag;
} s_line[LINE];
static int s_sent, s_taken;
static uint8_t s_payload[PM_VIDEO_PAYLOAD];

static void send(int frame, int frag, double at, double loss)
{
	if (drand48() < loss)
		return;
	assert(s_sent - s_taken < LINE);
	s_line[s_sent % LINE].at = at;
	s_line[s_sent % LINE].frame = frame;
	s_line[s_sent % LINE].frag = frag;
	s_sent++;
}

/* Returns how many fragments were asked for again. `know`: whether rx_poll() is told
   when the adapter was last looked at. */
static int simulate(double decode, double loss, int know, int *shown, double *delay)
{
	static uint8_t memory[RX_SLOTS * RX_SLOT_BYTES] __attribute__((aligned(64)));
	static double due[FRAMES];
	struct rx rx;
	int next = 0, again = 0, i, f;
	double t, looked = 0, busy_until = 0, polled = 0, look_at = 0;

	srand48(1);
	s_sent = s_taken = 0;
	*shown = 0;
	*delay = 0;
	rx_init(&rx, memory);
	for (t = 100; t < 100 + FRAMES * 16.7 + 200; t += 0.1) {
		struct pm_nack n;
		struct rx_slot *slot;

		if (next < FRAMES && t >= 100 + next * 16.7) { /* in bursts of 6, as the hosts do */
			for (i = 0; i < FRAGS; i++)
				send(next, i, t + i / 6 * 1.55, next ? loss : 0);
			due[next] = t + FRAGS / 6 * 1.55;
			next++;
		}
		/* idle: at once; decoding: every 5 ms and when that is done */
		if (t >= busy_until || t >= look_at) {
			for (i = s_taken; i < s_sent; i++)
				if (s_line[i % LINE].at <= t && s_line[i % LINE].frame >= 0) {
					struct pm_video v = {.frame = s_line[i % LINE].frame, .frag = s_line[i % LINE].frag, .nfrags = FRAGS,
							     .size = FRAGS * PM_VIDEO_PAYLOAD, .flags = s_line[i % LINE].frame ? 0 : PM_VIDEO_KEY};

					v.sum = adler32(1, s_payload, sizeof(s_payload));
					rx_video(&rx, &v, s_payload, sizeof(s_payload), 1, (uint32_t)t);
					s_line[i % LINE].frame = -1;
				}
			while (s_taken < s_sent && s_line[s_taken % LINE].frame < 0)
				s_taken++;
			looked = t;
			look_at = t + 5;
		}
		if (t >= busy_until && (slot = rx_take(&rx))) {
			++*shown;
			*delay += t - due[slot->frame];
			rx_release(slot);
			busy_until = t + decode * (0.6 + 0.8 * drand48()); /* no two pictures are alike */
			look_at = t + 5;
		}
		if (t - polled >= 1) { /* the thread for that goes before the decoder */
			polled = t;
			if (rx_poll(&rx, &n, (uint32_t)t, know ? (uint32_t)looked : (uint32_t)t))
				for (f = n.frame, i = 0; i < FRAGS && f < next && !(n.flags & PM_NACK_IDR); i++)
					if ((n.flags & PM_NACK_WHOLE || n.missing[i / 32] >> (i % 32) & 1) && due[f] - FRAGS / 6 * 1.55 + i / 6 * 1.55 <= t) {
						again++;
						send(f, i, t + 1, loss);
					}
		}
	}
	*delay /= *shown ? *shown : 1;
	return again;
}

int main(void)
{
	static const double decode[] = {2, 7, 11, 13}, loss[] = {0, 0.01, 0.05};
	unsigned i, j;

	for (i = 0; i < 4; i++)
		for (j = 0; j < 3; j++) {
			int shown, shown_before, before, again;
			double delay, delay_before;

			before = simulate(decode[i], loss[j], 0, &shown_before, &delay_before);
			again = simulate(decode[i], loss[j], 1, &shown, &delay);
			printf("decoding %2.0f ms, loss %.0f%%: %5d asked for again (%5d without knowing), shown %d (%d), delay %.2f (%.2f) ms\n", decode[i],
			       loss[j] * 100, again, before, shown, shown_before, delay, delay_before);
			if (!loss[j])
				assert(!again && shown == FRAMES);
			assert(shown >= FRAMES * 0.99 && again <= before + 20);
			assert(again <= FRAMES * FRAGS * loss[j] * 1.6);
		}
	return 0;
}
