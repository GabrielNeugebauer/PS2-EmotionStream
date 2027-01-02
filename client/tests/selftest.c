/* Decodes a clip that is built into the ELF. No network or controller needed. */
#include <kernel.h>
#include <malloc.h>
#include <sifrpc.h>
#include <stdio.h>
#include <string.h>
#include <timer.h>

#include "../src/rx.h"
#include "../src/video.h"
#include "libmpeg.h"

extern unsigned char clip[];
extern unsigned int size_clip;

/* Checksum of everything decoded, to compare versions of the decoder. */
static u32 s_sum;
int __real_MPEG_DecodeAccessUnit(void);
int __wrap_MPEG_DecodeAccessUnit(void)
{
	int ok = __real_MPEG_DecodeAccessUnit();
	const u32 *p = (const u32 *)((u32)MPEG_Frame(0) | 0x20000000); /* uncached */
	u32 i;

	for (i = 0; i < 640 * 448 * 3 / 8; i++)
		s_sum = (s_sum << 5 | s_sum >> 27) ^ p[i];
	return ok;
}

/* One line of text over the picture. */
static void show(const char *s)
{
	extern const u8 msx[];
	static u8 canvas[UI_MAX_W * UI_MAX_H];
	int x, i, j;

	memset(canvas, COL_NONE, sizeof(canvas));
	memset(canvas + UI_MAX_W * 8, COL_BACK, UI_MAX_W * 12);
	for (x = 8; *s; s++, x += 8)
		for (j = 0; j < 8; j++)
			for (i = 0; i < 8; i++)
				if (msx[(u8)*s * 8 + j] & (0x80 >> i))
					canvas[(10 + j) * UI_MAX_W + x + i] = COL_TEXT;
	video_set_ui(canvas);
}

uint32_t plat_ticks(void)
{
	return cpu_ticks();
}

/* Every other time, the picture comes in packets, just as many as are needed. */
static const u8 *s_from;
static u8 *s_to;
static u32 s_whole, s_here;
static int s_begun;

static int arriving(void *arg, int slices, int *waited)
{
	(void)arg;
	while (s_begun < slices && s_here < s_whole) {
		u32 n = s_whole - s_here < PM_VIDEO_PAYLOAD ? s_whole - s_here : PM_VIDEO_PAYLOAD;

		memcpy((void *)((u32)(s_to + s_here) | 0x20000000), s_from + s_here, n);
		s_begun += rx_slices(s_from + s_here, n);
		s_here += n;
		*waited = 1;
	}
	return s_here;
}

int main(void)
{
	char text[64];
	/* clip: repeated { u32 size, frame bytes } */
	static u8 au[256 * 1024] __attribute__((aligned(64)));
	u32 pos, n, bad = 0, passes = 0;

	sceSifInitRpc(0);
	ChangeThreadPriority(GetThreadId(), 0x60);
	printf("SELFTEST start, clip %u bytes\n", size_clip);
	if (video_init(VIDEO_1080I) < 0) {
		printf("SELFTEST FAIL video_init\n");
		SleepThread();
	}
	for (;;) {
		u64 busy = 0;

		s_sum = 0;
		for (pos = 0, n = 0; pos + 4 <= size_clip; n++) {
			u32 size, t0;
			memcpy(&size, clip + pos, 4);
			if (passes % 2) {
				s_from = clip + pos + 4;
				s_to = au;
				s_whole = size;
				s_here = s_begun = 0;
				SyncDCache(au, au + sizeof(au));
			} else {
				memcpy(au, clip + pos + 4, size);
			}
			pos += 4 + size;
			t0 = cpu_ticks();
			if (!video_decode(au, size, 1, passes % 2 ? arriving : NULL, NULL)) {
				printf("SELFTEST bad frame %u\n", n);
				bad++;
			}
			busy += (u32)(cpu_ticks() - t0);
			video_present(1, passes > 0, NULL);
		}
		passes++;
		snprintf(text, sizeof(text), "%u+%u %uus sum %08x", n, bad, (u32)(busy / n / 295), s_sum);
		printf("SELFTEST pass %u: %s\n", passes, text);
		show(text);
	}
}
