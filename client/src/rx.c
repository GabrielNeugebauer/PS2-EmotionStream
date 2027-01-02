#include "rx.h"

#include <string.h>

enum { FREE, FILLING, COMPLETE, READY, DECODING };

#define NACK_AFTER_MS 4    /* quiet time before the tail of a frame counts as lost */
#define NACK_REPEAT_MS 6
#define GIVE_UP_MS 60      /* a keyframe is quicker than waiting any longer */
#define IDR_REPEAT_MS 60

#define barrier() __asm__ __volatile__("" ::: "memory")

/* The sum of four 16-bit numbers. */
static inline uint32_t sum4(uint64_t x)
{
	return (x & 0xffff) + (x >> 16 & 0xffff) + (x >> 32 & 0xffff) + (uint32_t)(x >> 48);
}

/* Adler-32, as in zlib. Every byte of the stream goes through here, so it takes
   eight at a time (little endian): the even and the odd ones are added up as four
   16-bit numbers each, which cannot overflow within 22 rounds. */
uint32_t adler32(uint32_t sum, const uint8_t *p, uint32_t len)
{
	const uint64_t mask = 0x00ff00ff00ff00ffull;
	uint32_t a = sum & 0xffff, b = sum >> 16;

	while (len) {
		uint32_t n = len > 5552 ? 5552 : len; /* no overflow before the modulo */
		len -= n;
		for (; n && (uintptr_t)p % 8; n--) {
			a += *p++;
			b += a;
		}
		while (n >= 8) {
			uint32_t rounds = n / 8 > 22 ? 22 : n / 8, i;
			uint64_t even = 0, odd = 0, before_even = 0, before_odd = 0;

			for (i = 0; i < rounds; i++, p += 8) {
				uint64_t x;
				if (i % 8 == 0)
					__builtin_prefetch(p + 64);
				memcpy(&x, __builtin_assume_aligned(p, 8), 8);
				before_even += even;
				before_odd += odd;
				even += x & mask;
				odd += x >> 8 & mask;
			}
			b += rounds * 8 * a + 8 * (sum4(before_even) + sum4(before_odd));
			/* within eight bytes, the first counts eight times and so on */
			b += 8 * (even & 0xffff) + 6 * (even >> 16 & 0xffff) + 4 * (even >> 32 & 0xffff) + 2 * (even >> 48);
			b += 7 * (odd & 0xffff) + 5 * (odd >> 16 & 0xffff) + 3 * (odd >> 32 & 0xffff) + (odd >> 48);
			a += sum4(even) + sum4(odd);
			n -= rounds * 8;
		}
		while (n--) {
			a += *p++;
			b += a;
		}
		a %= 65521;
		b %= 65521;
	}
	return b << 16 | a;
}

/* Writes 16 bytes. On the PS2 past the data cache, which the decoder needs for
   better things, and which would read from memory first what is overwritten here. */
static inline void put16(uint8_t *to, uint64_t a, uint64_t b)
{
#ifdef _EE
	uint64_t both;

	__asm__ __volatile__("pcpyld %0, %2, %1\n\tsq %0, 0(%3)" : "=&r"(both) : "r"(a), "r"(b), "r"((uint32_t)to | 0x20000000) : "memory");
#else
	memcpy(to, &a, 8);
	memcpy(to + 8, &b, 8);
#endif
}

static inline void put1(uint8_t *to, uint8_t value)
{
#ifdef _EE
	to = (uint8_t *)((uint32_t)to | 0x20000000);
#endif
	*(volatile uint8_t *)to = value;
}

/* adler32() and a copy in one go. `to` is aligned to 16 bytes, `from` is not: packets
   start 2 bytes off a word boundary. At most 5552 bytes. */
static uint32_t copy_sum(uint32_t sum, uint8_t *to, const uint8_t *from, uint32_t len)
{
	struct unaligned { uint64_t v; } __attribute__((packed, may_alias));
	const uint64_t mask = 0x00ff00ff00ff00ffull;
	uint32_t a = sum & 0xffff, b = sum >> 16;

	while (len >= 16) {
		uint32_t n = len / 16 > 8 ? 8 : len / 16, i; /* two cache lines */
		uint64_t even = 0, odd = 0, before_even = 0, before_odd = 0;

		__builtin_prefetch(from + 128);
		for (i = 0; i < n; i++, from += 16, to += 16) {
			uint64_t x = ((const struct unaligned *)from)[0].v, y = ((const struct unaligned *)from)[1].v;

			put16(to, x, y);
			if (i == 3)
				__builtin_prefetch(from + 144);
			before_even += 2 * even + (x & mask);
			before_odd += 2 * odd + (x >> 8 & mask);
			even += (x & mask) + (y & mask);
			odd += (x >> 8 & mask) + (y >> 8 & mask);
		}
		b += n * 16 * a + 8 * (sum4(before_even) + sum4(before_odd));
		b += 8 * (even & 0xffff) + 6 * (even >> 16 & 0xffff) + 4 * (even >> 32 & 0xffff) + 2 * (even >> 48);
		b += 7 * (odd & 0xffff) + 5 * (odd >> 16 & 0xffff) + 3 * (odd >> 32 & 0xffff) + (odd >> 48);
		a += sum4(even) + sum4(odd);
		len -= n * 16;
	}
	while (len--) {
		put1(to++, *from);
		a += *from++;
		b += a;
	}
#ifdef _EE
	__asm__ __volatile__("sync.l" ::: "memory");
#endif
	return b % 65521 << 16 | a % 65521;
}

/* The IPU reads further than what it decodes. So a slice only counts as begun once there
   are some bytes after its start code. */
#define READ_AHEAD 32

/* Start codes that fall on the end are missed. That only makes the decoder wait for a
   little more than it needs. */
int rx_slices(const uint8_t *p, uint32_t len)
{
	struct unaligned { uint64_t v; } __attribute__((packed, may_alias));
	const uint64_t ones = 0x0101010101010101ull;
	uint32_t i, k;
	int n = 0;

	for (i = 0; i + 12 <= len; i += 8) {
		uint64_t x = ((const struct unaligned *)(p + i))->v;

		if (!((x - ones) & ~x & ones << 7)) /* no zero among them */
			continue;
		for (k = i; k < i + 8; k++)
			n += !p[k] && !p[k + 1] && p[k + 2] == 1 && p[k + 3] >= 1 && p[k + 3] <= 0xaf;
	}
	for (; i + 4 <= len; i++)
		n += !p[i] && !p[i + 1] && p[i + 2] == 1 && p[i + 3] >= 1 && p[i + 3] <= 0xaf;
	return n;
}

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
		if ((s->state == FILLING || s->state == COMPLETE) && (int32_t)(s->frame - frame) < 0) {
			if (s->early)
				s->given_up = 1; /* free once the decoder knows */
			else
				s->state = FREE;
		}
	}
}

/* Early frames that the decoder has finished with before they were complete. */
static void free_released(struct rx *rx)
{
	int i;

	for (i = 0; i < RX_SLOTS; i++)
		if (rx->slot[i].early && rx->slot[i].released) {
			rx->slot[i].early = 0;
			barrier();
			rx->slot[i].state = FREE;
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
		s->arrived = s->slices = 0;
		s->first_at = s->ready_at = 0;
		s->early = s->given_up = s->released = 0;
		s->state = FILLING;
		return s;
	}
	return NULL;
}

int rx_video(struct rx *rx, const struct pm_video *v, const uint8_t *payload, uint32_t len, uint32_t sum, uint32_t now)
{
	struct rx_slot *s;
	int ready = 0;

	free_released(rx);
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
	if (copy_sum(sum, s->data + v->frag * PM_VIDEO_PAYLOAD, payload, len) != v->sum)
		return 0;
	s->have[v->frag / 32] |= 1u << (v->frag % 32);
	if (v->frag > s->highest)
		s->highest = v->frag;
	s->begins[v->frag] = rx_slices(payload, len);
	s->at_end[v->frag] = len > READ_AHEAD ? rx_slices(payload + len - READ_AHEAD, READ_AHEAD) : 0;
	while (s->arrived < s->nfrags && s->have[s->arrived / 32] >> (s->arrived % 32) & 1) {
		int begins = s->begins[s->arrived] - s->at_end[s->arrived];

		if (s->arrived)
			begins += s->at_end[s->arrived - 1];
		s->arrived++;
		barrier(); /* the decoder looks at them the other way round */
		s->slices += begins;
	}
	if (!s->first_at && (s->slices > 1 || s->arrived == s->nfrags))
		s->first_at = plat_ticks();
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
		s->state = s->early ? DECODING : READY;
		rx->next++;
		rx->stalled = 0;
		ready++;
	}
	return ready;
}

/* Whether nothing has come for `ms`, although somebody looked. */
static int quiet(struct rx *rx, uint32_t since, uint32_t ms, uint32_t now, uint32_t looked)
{
	if (now - since < ms)
		return 0;
	if ((int32_t)(looked - since) >= (int32_t)ms)
		return 1;
	rx->unsure = 1;
	return 0;
}

int rx_poll(struct rx *rx, struct pm_nack *n, uint32_t now, uint32_t looked)
{
	struct rx_slot *s;
	int i, last;

	rx->unsure = 0;
	free_released(rx);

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
		return rx_poll(rx, n, now, looked);
	}

	s = find(rx, rx->next);
	n->frame = rx->next;
	memset(n->missing, 0, sizeof(n->missing));
	if (!s) {
		/* A later frame overtook it: every fragment is missing. */
		if (!quiet(rx, rx->stall_ms, rx->stalled > 1 ? rx->stalled * NACK_REPEAT_MS : NACK_AFTER_MS, now, looked))
			return 0;
		rx->stalled++;
		n->flags = PM_NACK_WHOLE;
		return 1;
	}
	if (s->nack_ms && !quiet(rx, s->nack_ms, NACK_REPEAT_MS, now, looked))
		return 0;
	/* The tail may simply not have been sent yet. */
	last = s->highest;
	if (rx->newest != rx->next || (s->got < s->nfrags && quiet(rx, s->last_ms, NACK_AFTER_MS, now, looked)))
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

struct rx_slot *rx_take_early(struct rx *rx)
{
	struct rx_slot *s;

	if (rx->need_idr || rx_ready(rx) || !(s = find(rx, rx->next)) || s->early || s->slices < 2)
		return NULL;
	s->early = 1;
	barrier();
	return s;
}

int rx_arrived(const struct rx_slot *slot, int slices)
{
	int begun = slot->slices;

	barrier();
	if (slot->arrived == slot->nfrags)
		return slot->size;
	if (slot->given_up)
		return -1;
	return begun >= slices ? slot->arrived * PM_VIDEO_PAYLOAD : 0;
}

int rx_news(struct rx *rx)
{
	int i, news = 0;

	if (!rx->want)
		return 0;
	for (i = 0; i < RX_SLOTS; i++) {
		const struct rx_slot *s = &rx->slot[i];

		if (s->early ? !s->released : s->state == FILLING && s->frame == rx->next)
			news |= rx_arrived(s, rx->want) != 0;
	}
	if (news)
		rx->want = 0;
	return news;
}

void rx_release(struct rx_slot *slot)
{
	barrier();
	if (slot->early)
		slot->released = 1; /* it may not be complete, and another thread busy with it */
	else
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
