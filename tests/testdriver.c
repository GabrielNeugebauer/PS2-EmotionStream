/* client/vendor/netman/rpc_server.c on the PC, with the IOP's side of the ring
   made up. Frames come in groups at every point where an interrupt is possible.
   Each has to be seen once, in order and whole, and every buffer has to come back. */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rpc_server.c"

#define FRAMES 200000
#define RING NETMAN_RPC_BLOCK_SIZE
#define CHECK(x) ((x) ? (void)0 : (printf("line %d: %s, after %u frames\n", __LINE__, #x, s_seen), exit(1)))

struct packet {
	int used;
	unsigned char data[NETMAN_MAX_FRAME_SIZE];
};
static struct packet s_pool[128];
static struct NetManBD s_iop[RING]; /* the IOP's copy of the ring */
static unsigned s_sent, s_seen, s_write, s_len, s_restarted, s_lwip, s_returns;
static int s_wakeups, s_disabled, s_started;
static jmp_buf s_end;

static unsigned length_of(unsigned i) { return 60 + i * 7919 % 1455; }
static int is_ours(unsigned i) { return i / 50 % 7 ? i % 13 != 0 : i % 2; }

/* As EnQFrame() and sendFramesToEE() of the IOP's half: up to eight, one interrupt. */
static void arrive(void)
{
	int n = rand() % 9, i;

	if (!s_started || s_disabled || rand() % 3 == 0)
		return;
	for (i = 0; i < n && s_sent < FRAMES && s_iop[s_write].length == 0; i++) {
		struct NetManBD *bd = &s_iop[s_write];
		unsigned len = length_of(s_sent), k;
		unsigned char *out = bd->payload;

		for (k = 0; k < len; k++)
			out[k] = s_sent + k;
		bd->length = len;
		FrameBufferStatus[s_write] = *bd;
		s_write = (s_write + 1) % RING;
		s_sent++;
	}
	if (!i)
		return;
	s_restarted = 0;
	HandleRxEvent(5);
	CHECK(s_restarted); /* or nothing would ever arrive again */
}

static void look(const unsigned char *frame, unsigned size)
{
	unsigned k;

	CHECK(size == length_of(s_seen));
	for (k = 0; k < size; k++)
		CHECK(frame[k] == (unsigned char)(s_seen + k));
	s_seen++;
}

int net_frame(const u8 *frame, u32 size)
{
	arrive();
	if (!is_ours(s_seen))
		return 0;
	look(frame, size);
	arrive();
	return 1;
}

void *NetManNetProtStackAllocRxPacket(unsigned int length, void **payload)
{
	int i;

	(void)length;
	arrive();
	for (i = 0; s_pool[i].used; i++)
		CHECK(i < 127);
	s_pool[i].used = 1;
	*payload = s_pool[i].data;
	return &s_pool[i];
}

void NetManNetProtStackReallocRxPacket(void *packet, unsigned int length) { s_len = length; (void)packet; arrive(); }

void NetManNetProtStackEnQRxPacket(void *packet)
{
	look(((struct packet *)packet)->data, s_len);
	((struct packet *)packet)->used = 0;
	s_lwip++;
	arrive();
}

u32 sceSifSetDma(SifDmaTransfer_t *d, s32 n)
{
	CHECK(n == 1 && d->size > 0 && (char *)d->dest + d->size <= (char *)(s_iop + RING));
	arrive();
	if (rand() % 20 == 0)
		return 0; /* busy */
	memcpy(d->dest, d->src, d->size);
	s_returns++;
	arrive();
	return 1;
}

void SleepThread(void)
{
	int tries;

	if (s_seen == FRAMES)
		longjmp(s_end, 1);
	for (tries = 0; !s_wakeups; tries++) {
		CHECK(tries < 1000); /* asleep for ever */
		arrive();
	}
	s_wakeups--; /* the kernel counts those that come before it sleeps */
}

s32 iWakeupThread(s32 id) { (void)id; s_wakeups++; return 0; }
void isceSifSetDChain(void) { s_restarted = 1; }
int DIntr(void) { s_disabled = 1; return 1; }
int EIntr(void) { s_disabled = 0; arrive(); return 0; }
void sceSifWriteBackDCache(void *p, int size) { (void)p, (void)size; }

int main(void)
{
	int i, used = 0;

	srand(1);
	FrameBufferStatus = calloc(RING, sizeof(*FrameBufferStatus));
	RxIOPFrameBufferStatus = s_iop;
	for (i = 0; i < RING; i++)
		s_iop[i].length = 0xffff;
	CHECK(NetManRPCAllocRxBuffers() == 0);
	s_started = 1;
	if (!setjmp(s_end))
		NETMAN_RxThread(NULL);
	for (i = 0; i < 128; i++)
		used += s_pool[i].used;
	CHECK(used == RING);
	for (i = 0; i < RING; i++)
		CHECK(s_iop[i].length == 0);
	printf("%u frames, %u to lwIP, %u returns\n", s_seen, s_lwip, s_returns);
	return 0;
}
