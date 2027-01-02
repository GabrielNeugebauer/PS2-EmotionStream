#include "rx.h"

#include <string.h>

enum { FREE, FILLING, COMPLETE, READY, DECODING };

#define NACK_AFTER_MS 4    /* quiet time before the tail of a frame counts as lost */
#define NACK_REPEAT_MS 6
#define GIVE_UP_MS 60      /* a keyframe is quicker than waiting any longer */
#define IDR_REPEAT_MS 60

#define barrier() __asm__ __volatile__("" ::: "memory")

void rx_init(struct rx *rx, uint8_t *memory)
{
	int i;

	memset(rx, 0, sizeof(*rx));
	for (i = 0; i < RX_SLOTS; i++)
		rx->slot[i].data = memory + i * RX_SLOT_BYTES;
	rx->need_idr = 1;
}

static struct rx_slot *find(struct rx *rx, uint32_t frame)
{
	int i;

	for (i = 0; i < RX_SLOTS; i++)
		if ((rx->slot[i].state == FILLING || rx->slot[i].state == COMPLETE) && rx->slot[i].frame == frame)
			return &rx->slot[i];
	return NULL;
}

/* Forget undelivered frames older than `frame`. */
static void drop_before(struct rx *rx, uint32_t frame)
{
	int i;

	for (i = 0; i < RX_SLOTS; i++) {
		struct rx_slot *s = &rx->slot[i];
		if ((s->state == FILLING || s->state == COMPLETE) && (int32_t)(s->frame - frame) < 0)
			s->state = FREE;
	}
}

static void give_up(struct rx *rx)
{
	rx->lost += rx->newest - rx->next + 1;
	drop_before(rx, rx->newest + 1);
	rx->next = rx->newest + 1;
	rx->need_idr = 1;
	rx->stalled = 0;
}

static struct rx_slot *allocate(struct rx *rx, const struct pm_video *v)
{
	int i;

	for (i = 0; i < RX_SLOTS; i++) {
		struct rx_slot *s = &rx->slot[i];
		if (s->state != FREE)
			continue;
		s->frame = v->frame;
		s->size = v->size;
		s->nfrags = v->nfrags;
		s->key = v->flags & PM_VIDEO_KEY;
		s->input = v->input;
		s->got = 0;
		s->highest = 0;
		s->nack_ms = 0;
		memset(s->have, 0, sizeof(s->have));
		s->state = FILLING;
		return s;
	}
	return NULL;
}

int rx_video(struct rx *rx, const struct pm_video *v, const uint8_t *payload, uint32_t len, uint32_t now)
{
	struct rx_slot *s;
	int ready = 0;

	if (!v->nfrags || v->nfrags > PM_MAX_FRAGS || v->frag >= v->nfrags ||
	    v->size <= (v->nfrags - 1u) * PM_VIDEO_PAYLOAD || v->size > v->nfrags * PM_VIDEO_PAYLOAD ||
	    len != (v->frag + 1u < v->nfrags ? PM_VIDEO_PAYLOAD : v->size - v->frag * PM_VIDEO_PAYLOAD))
		return 0;
	if ((int32_t)(v->frame - rx->next) < 0)
		return 0;

	if (rx->need_idr) {
		if (!(v->flags & PM_VIDEO_KEY))
			return 0;
		drop_before(rx, v->frame);
		rx->next = v->frame;
		rx->newest = v->frame;
		rx->need_idr = 0;
		rx->stalled = 0;
	}
	if ((int32_t)(v->frame - rx->newest) > 0)
		rx->newest = v->frame;

	s = find(rx, v->frame);
	if (!s)
		s = allocate(rx, v);
	if (!s) {
		/* The decoder is too far behind to ever use this. */
		give_up(rx);
		return 0;
	}
	if (s->state != FILLING || s->nfrags != v->nfrags || s->size != v->size)
		return 0;
	s->last_ms = now;
	if (s->have[v->frag / 32] >> (v->frag % 32) & 1)
		return 0;
	s->have[v->frag / 32] |= 1u << (v->frag % 32);
	copy_packet(s->data + v->frag * PM_VIDEO_PAYLOAD, payload, len);
	if (v->frag > s->highest)
		s->highest = v->frag;
	if (++s->got < s->nfrags)
		return 0;
	s->state = COMPLETE;

	/* A whole keyframe makes everything before it irrelevant. */
	if (s->key && s->frame != rx->next) {
		rx->lost += s->frame - rx->next;
		drop_before(rx, s->frame);
		rx->next = s->frame;
	}
	while ((s = find(rx, rx->next)) && s->state == COMPLETE) {
		barrier();
		s->ready_at = plat_ticks();
		barrier();
		s->state = READY;
		rx->next++;
		rx->stalled = 0;
		ready++;
	}
	return ready;
}

int rx_poll(struct rx *rx, struct pm_nack *n, uint32_t now)
{
	struct rx_slot *s;
	int i, last;

	if (rx->need_idr) {
		if (rx->idr_ms && now - rx->idr_ms < IDR_REPEAT_MS)
			return 0;
		rx->idr_ms = stamp(now);
		n->frame = rx->next;
		n->flags = PM_NACK_IDR;
		memset(n->missing, 0, sizeof(n->missing));
		return 1;
	}
	rx->idr_ms = 0;

	if ((int32_t)(rx->newest - rx->next) < 0)
		return 0; /* everything seen so far has been delivered */
	if (!rx->stalled) {
		rx->stalled = 1;
		rx->stall_ms = now;
	}
	if (now - rx->stall_ms > GIVE_UP_MS) {
		give_up(rx);
		return rx_poll(rx, n, now);
	}

	s = find(rx, rx->next);
	n->frame = rx->next;
	memset(n->missing, 0, sizeof(n->missing));
	if (!s) {
		/* A later frame overtook it: every fragment is missing. */
		if (now - rx->stall_ms < NACK_AFTER_MS)
			return 0;
		if (rx->stalled > 1 && now - rx->stall_ms < (uint32_t)rx->stalled * NACK_REPEAT_MS)
			return 0;
		rx->stalled++;
		n->flags = PM_NACK_WHOLE;
		return 1;
	}
	if (s->nack_ms && now - s->nack_ms < NACK_REPEAT_MS)
		return 0;
	/* The tail may simply not have been sent yet. */
	last = s->highest;
	if (rx->newest != rx->next || now - s->last_ms >= NACK_AFTER_MS)
		last = s->nfrags;
	n->flags = 0;
	for (i = 0; i < last; i++) {
		if (!(s->have[i / 32] >> (i % 32) & 1)) {
			n->missing[i / 32] |= 1u << (i % 32);
			n->flags = 4;
		}
	}
	if (!n->flags)
		return 0;
	n->flags = 0;
	s->nack_ms = stamp(now);
	return 1;
}

struct rx_slot *rx_take(struct rx *rx)
{
	struct rx_slot *best = NULL;
	int i;

	for (i = 0; i < RX_SLOTS; i++) {
		struct rx_slot *s = &rx->slot[i];
		if (s->state == READY && (!best || (int32_t)(s->frame - best->frame) < 0))
			best = s;
	}
	if (best) {
		best->state = DECODING;
		barrier();
	}
	return best;
}

void rx_release(struct rx_slot *slot)
{
	barrier();
	slot->state = FREE;
}

int rx_ready(const struct rx *rx)
{
	int i, n = 0;

	for (i = 0; i < RX_SLOTS; i++)
		n += rx->slot[i].state == READY;
	return n;
}

void rx_lost_reference(struct rx *rx)
{
	rx->need_idr = 1;
}
