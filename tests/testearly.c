/* Hands pictures to the decoder while they are still arriving, with packets lost, twice
   and in the wrong order, and a decoder that fails at times. What the decoder is told it
   may use has to be right, and the pictures have to come in order. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "rx.c"

#define MAX_BYTES (40 * PM_VIDEO_PAYLOAD)
#define KEPT 64 /* pictures that can be sent again */

uint32_t plat_ticks(void)
{
	return 1;
}

static struct picture {
	uint32_t frame, size;
	int key;
	uint8_t data[MAX_BYTES + 16];
} s_sent[KEPT];

static int naive(const uint8_t *p, uint32_t len)
{
	uint32_t i;
	int n = 0;

	for (i = 0; i + 4 <= len; i++)
		n += !p[i] && !p[i + 1] && p[i + 2] == 1 && p[i + 3] >= 1 && p[i + 3] <= 0xaf;
	return n;
}

static void make(struct picture *p, uint32_t frame, int key)
{
	uint32_t i;

	p->frame = frame;
	p->key = key;
	p->size = 1 + rand() % MAX_BYTES;
	for (i = 0; i < p->size; i++)
		p->data[i] = rand() % 4 ? rand() : rand() % 3; /* many zeros and ones */
	for (i = 0; i + 4 <= p->size; i += 1 + rand() % 900)
		memcpy(p->data + i, (uint8_t[]){0, 0, 1, 1 + rand() % 0xaf}, 4);
}

static int packet(struct rx *rx, const struct picture *p, int frag, uint32_t now)
{
	struct pm_video v = {.frame = p->frame, .frag = frag, .nfrags = (p->size + PM_VIDEO_PAYLOAD - 1) / PM_VIDEO_PAYLOAD,
			     .size = p->size, .flags = p->key ? PM_VIDEO_KEY : 0};
	uint32_t at = frag * PM_VIDEO_PAYLOAD, len = p->size - at < PM_VIDEO_PAYLOAD ? p->size - at : PM_VIDEO_PAYLOAD;
	uint8_t copy[PM_VIDEO_PAYLOAD + 16];

	memcpy(copy + 2, p->data + at, len);
	v.sum = adler32(1, copy + 2, len);
	return rx_video(rx, &v, copy + 2, len, 1, now);
}

int main(void)
{
	static uint8_t memory[RX_SLOTS * RX_SLOT_BYTES] __attribute__((aligned(64)));
	static struct rx rx;
	static struct { uint32_t frame; int frag; } queue[4000];
	int round, i, n, early = 0, whole = 0, given_up = 0, failed = 0, checked = 0;

	for (i = 0; i < 20000; i++) {
		uint8_t b[300];
		uint32_t len = rand() % 290, skip = rand() % 8;

		for (n = 0; n < 300; n++)
			b[n] = rand() % 3 ? rand() % 3 : rand();
		assert(rx_slices(b + skip, len) == naive(b + skip, len));
	}
	for (round = 0; round < 12; round++) {
		double loss = (double[]){0, 0.02, 0.2, 0.5}[round % 4];
		uint32_t now = 1000, frame = 1, last = 0;
		struct rx_slot *slot = NULL;
		int queued = 0, slice = 1, need_key = 1, want_key = 1, after_failure = 0, step;

		rx_init(&rx, memory);
		for (step = 0; step < 40000; step++) {
			struct pm_nack nack;

			if (rand() % 20 == 0)
				now++;
			if (queued < 60 && rand() % 30 == 0) { /* the next picture */
				struct picture *p = &s_sent[frame % KEPT];

				make(p, frame, want_key || rand() % 100 == 0);
				want_key = 0;
				for (i = 0; i * PM_VIDEO_PAYLOAD < (int)p->size; i++)
					if (drand48() >= loss)
						queue[queued].frame = frame, queue[queued++].frag = i;
				frame++;
			}
			if (queued && rand() % 2) { /* mostly in order, sometimes twice */
				i = rand() % 10 ? 0 : rand() % queued;
				if (s_sent[queue[i].frame % KEPT].frame == queue[i].frame)
					packet(&rx, &s_sent[queue[i].frame % KEPT], queue[i].frag, now);
				if (rand() % 20) {
					memmove(queue + i, queue + i + 1, (queued - i - 1) * sizeof(*queue));
					queued--;
				}
			}
			if (rand() % 10 == 0 && rx_poll(&rx, &nack, now, now)) {
				const struct picture *p = &s_sent[nack.frame % KEPT];

				if (nack.flags & PM_NACK_IDR)
					want_key = 1;
				else if (p->frame == nack.frame && queued < 3000)
					for (i = 0; i * PM_VIDEO_PAYLOAD < (int)p->size; i++)
						if ((nack.flags & PM_NACK_WHOLE || nack.missing[i / 32] >> (i % 32) & 1) && drand48() >= loss)
							queue[queued].frame = nack.frame, queue[queued++].frag = i;
			}
			if (!slot && rand() % 3 == 0) {
				rx.want = 2;
				slot = rx_take(&rx);
				if (slot)
					whole++;
				else if ((slot = rx_take_early(&rx)))
					early++;
				slice = 1;
				if (slot && need_key && !slot->key) {
					rx_release(slot);
					slot = NULL;
				}
				if (slot) {
					assert(slot->key || slot->frame == last + 1);
					/* the same again only if it was a damaged keyframe */
					assert((int32_t)(slot->frame - last) > 0 || (slot->frame == last && need_key && after_failure));
					after_failure = 0;
					last = slot->frame;
					need_key = 0;
				}
			}
			if (slot && rand() % 2) {
				const struct picture *p = &s_sent[slot->frame % KEPT];

				n = rx_arrived(slot, slice + 1);
				if (rand() % 3000 == 0) { /* damaged, says the decoder */
					failed++;
					after_failure = 1;
					rx_release(slot);
					rx_lost_reference(&rx);
					slot = NULL;
					need_key = 1;
				} else if (n < 0) {
					given_up++;
					rx_release(slot);
					slot = NULL;
					need_key = 1;
				} else if (n > 0) {
					checked++;
					assert(n == (int)slot->size || n % PM_VIDEO_PAYLOAD == 0);
					assert(n == (int)slot->size || naive(slot->data, n - READ_AHEAD + 3) >= slice + 1); /* begin before that */
					if (p->frame == slot->frame)
						assert(slot->size == p->size && !memcmp(slot->data, p->data, n));
					slice++;
					if (n == (int)slot->size) {
						rx_release(slot);
						slot = NULL;
					}
				}
				/* whoever waits is told */
				if (slot && !rx_arrived(slot, slice + 1)) {
					rx.want = slice + 1;
					assert(!rx_news(&rx));
				}
			}
		}
		assert(last > (loss < 0.3 ? 500 : 50));
	}
	printf("%d pictures taken early, %d whole; %d looks at the data were right, %d given up, %d failed\n", early, whole, checked, given_up, failed);
	assert(early > 1000 && whole && given_up);
	return 0;
}
