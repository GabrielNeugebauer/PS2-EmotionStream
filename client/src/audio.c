#include "audio.h"

#include <audsrv.h>
#include <kernel.h>
#include <loadfile.h>
#include <stdio.h>
#include <string.h>

#include "session.h"

#define CHUNK 960 /* 5 ms, the host's packet size */
#define CHUNKS 16
#define BYTES_PER_MS 192
#define MAX_QUEUED (45 * BYTES_PER_MS) /* beyond this, drop sound instead of falling behind */
#define PREROLL (20 * BYTES_PER_MS)    /* silence after an underrun, to absorb jitter */

extern unsigned char freesd_irx[], audsrv_irx[];
extern unsigned int size_freesd_irx, size_audsrv_irx;
extern void *_gp;

static u8 s_ring[CHUNKS][CHUNK] __attribute__((aligned(64)));
static u32 s_len[CHUNKS];
static volatile u32 s_head, s_tail;
static volatile int s_playing;
static int s_sema = -1, s_ok;
static u8 s_stack[8192] __attribute__((aligned(16)));

static void audio_thread(void *arg)
{
	static const char silence[PREROLL];

	(void)arg;
	for (;;) {
		WaitSema(s_sema);
		while (s_tail != s_head) {
			u32 i = s_tail % CHUNKS;
			int queued = audsrv_queued();

			if (s_playing && queued < MAX_QUEUED) {
				if (queued <= 0)
					audsrv_play_audio(silence, PREROLL);
				audsrv_play_audio((char *)s_ring[i], s_len[i]);
			}
			s_tail++;
		}
	}
}

int audio_init(void)
{
	ee_sema_t sema;
	ee_thread_t th;
	int tid;

	if (SifExecModuleBuffer(freesd_irx, size_freesd_irx, 0, NULL, NULL) < 0 ||
	    SifExecModuleBuffer(audsrv_irx, size_audsrv_irx, 0, NULL, NULL) < 0 || audsrv_init() != 0)
		return -1;

	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	s_sema = CreateSema(&sema);
	memset(&th, 0, sizeof(th));
	th.func = audio_thread;
	th.stack = s_stack;
	th.stack_size = sizeof(s_stack);
	th.gp_reg = &_gp;
	th.initial_priority = 0x55;
	tid = CreateThread(&th);
	if (s_sema < 0 || tid < 0)
		return -1;
	StartThread(tid, NULL);
	s_ok = 1;
	return 0;
}

void audio_start(void)
{
	struct audsrv_fmt_t fmt = {.freq = 48000, .bits = 16, .channels = 2};

	if (!s_ok)
		return;
	audsrv_set_format(&fmt);
	audsrv_set_volume(MAX_VOLUME);
	s_playing = 1;
}

void audio_stop(void)
{
	if (!s_ok)
		return;
	s_playing = 0;
	audsrv_stop_audio();
}

/* Called from the network thread. */
void plat_audio(const uint8_t *pcm, uint32_t len)
{
	u32 i = s_head % CHUNKS;

	if (!s_ok || s_head - s_tail >= CHUNKS || len > CHUNK)
		return;
	memcpy(s_ring[i], pcm, len);
	s_len[i] = len;
	s_head++;
	SignalSema(s_sema);
}
