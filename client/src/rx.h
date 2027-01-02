/* Reassembles video frames from fragments and works out what to ask for again.
   The network thread calls rx_video/rx_poll; the decoder takes finished frames
   with rx_take/rx_release. Frames come out strictly in order, and never after a
   gap unless the next one is a keyframe. */
#ifndef PM_RX_H
#define PM_RX_H

#include "proto.h"

/* A clock for short times: 295 ticks a microsecond, wraps after 14 seconds. */
#define TICKS_PER_US 295
uint32_t plat_ticks(void);

/* A time to remember, where 0 means never. Rounded down: a time in the future
   would look like one long ago. */
static inline uint32_t stamp(uint32_t ms)
{
	return (ms - 1) | 1;
}

/* Packets start 2 bytes off a word boundary, and memcpy() goes byte by byte then.
   `to` is aligned. */
static inline void copy_packet(uint8_t *to, const uint8_t *from, uint32_t len)
{
	struct unaligned { uint64_t v; } __attribute__((packed, may_alias));
	const struct unaligned *f = (const void *)from;
	uint64_t __attribute__((may_alias)) *t = (void *)to;
	uint32_t i, n = len / 8;

	for (i = 0; i + 4 <= n; i += 4) {
		uint64_t a = f[i].v, b = f[i + 1].v, c = f[i + 2].v, d = f[i + 3].v;
		t[i] = a;
		t[i + 1] = b;
		t[i + 2] = c;
		t[i + 3] = d;
	}
	for (i *= 8; i < len; i++)
		to[i] = from[i];
}

/* Adler-32, as in zlib. */
uint32_t adler32(uint32_t sum, const uint8_t *p, uint32_t len);

#define RX_SLOTS 6
#define RX_FRAME_MAX (PM_MAX_FRAGS * PM_VIDEO_PAYLOAD)
#define RX_SLOT_BYTES (RX_FRAME_MAX + 64) /* room for alignment padding */

struct rx_slot {
	volatile int state;
	uint32_t frame;
	uint32_t size;
	uint16_t nfrags, got, highest;
	uint8_t key, input;
	uint32_t ready_at; /* plat_ticks() */
	uint32_t last_ms, nack_ms;
	uint32_t have[PM_MAX_FRAGS / 32];
	uint8_t *data;
};

struct rx {
	struct rx_slot slot[RX_SLOTS];
	uint32_t next;     /* next frame to hand to the decoder */
	uint32_t newest;   /* newest frame seen */
	uint32_t idr_ms;   /* when a keyframe was last asked for */
	uint32_t stall_ms; /* since when `next` has been holding others up */
	int stalled;
	int unsure;        /* rx_poll() needs a newer `looked` to decide */
	volatile int need_idr;
	volatile uint32_t lost; /* frames given up on */
};

/* `memory` is RX_SLOTS * RX_SLOT_BYTES, 64-byte aligned, and on the PS2 not in the
   data cache. */
void rx_init(struct rx *rx, uint8_t *memory);

/* `sum` is the checksum of what came before the payload. Returns how many frames became
   ready for the decoder. */
int rx_video(struct rx *rx, const struct pm_video *v, const uint8_t *payload, uint32_t len, uint32_t sum, uint32_t now);

/* Returns 1 if frame, flags and missing in `n` were filled in and should be sent.
   `looked` is when everything that had arrived was last taken out of the network
   adapter: until then, silence does not mean that something is lost. */
int rx_poll(struct rx *rx, struct pm_nack *n, uint32_t now, uint32_t looked);

/* Decoder side. */
struct rx_slot *rx_take(struct rx *rx);
void rx_release(struct rx_slot *slot);
int rx_ready(const struct rx *rx);
void rx_lost_reference(struct rx *rx);

#endif
