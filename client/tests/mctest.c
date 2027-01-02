/* Compares libmpeg_mc.S with a simple version of the same: every position, with and
   without half pixels and differences. Then it measures, which only says something
   on a real console. Shows the result on the screen. */
#include <debug.h>
#include <kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libmpeg.h"
#include "libmpeg_internal.h"

#define OPS(k) {{_MPEG_##k##_full_put, _MPEG_##k##_full_add}, {_MPEG_##k##_x_put, _MPEG_##k##_x_add}, \
		{_MPEG_##k##_y_put, _MPEG_##k##_y_add}, {_MPEG_##k##_xy_put, _MPEG_##k##_xy_add}}
static const _MPEGMCOp s_ops[2][4][2] = {OPS(luma), OPS(chroma)};
static const char *const s_names[4] = {"full", "x", "y", "xy"};

#define REF ((u8 *)0x70000300)
#define DIFF ((s16 *)0x70000000)
#define OUT ((u8 *)0x70000900)

static int clamp(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* A pixel of the four macroblocks; plane 0 is Y, 1 and 2 are Cb and Cr. */
static int ref(int plane, int x, int y)
{
	int n = plane ? 8 : 16;
	const u8 *mb = REF + (x / n + y / n * 2) * 384;

	return mb[(plane ? 192 + plane * 64 : 0) + y % n * n + x % n];
}

static int wrong(int chroma, int half, int add, int x, int y)
{
	int n = chroma ? 8 : 16, plane, i, j, bad = 0;

	for (plane = chroma; plane <= chroma * 2; plane++)
		for (j = 0; j < n; j++)
			for (i = 0; i < n; i++) {
				int dx = half & 1, dy = half >> 1, at = (plane ? 192 + plane * 64 : 0) + j * n + i;
				int v = (ref(plane, x + i, y + j) + ref(plane, x + i + dx, y + j) + ref(plane, x + i, y + j + dy) +
					 ref(plane, x + i + dx, y + j + dy) + 2) >> 2;

				bad += OUT[at] != (add ? clamp(v + DIFF[at]) : v);
			}
	return bad;
}

static u32 cycles(void)
{
	u32 c;

	__asm__ __volatile__("mfc0 %0, $9" : "=r"(c));
	return c;
}

int main(void)
{
	int chroma, half, add, x, y, i, round, bad = 0, cases = 0;
	u32 t;

	init_scr();
	for (round = 0; round < 6; round++) {
		for (i = 0; i < 4 * 384; i++)
			REF[i] = round == 0 ? 255 : round == 1 ? 0 : round == 2 ? (rand() >> 8 & 1) * 255 : rand() >> 8;
		for (i = 0; i < 384; i++)
			DIFF[i] = round < 3 ? (rand() >> 8 & 1 ? 255 : -256) : round == 3 ? (rand() >> 8) % 4096 - 2048 : (rand() >> 8) % 41 - 20;
		for (chroma = 0; chroma < 2; chroma++)
			for (half = 0; half < 4; half++)
				for (add = 0; add < 2; add++)
					for (y = 0; y < 16 >> chroma; y++)
						for (x = 0; x < (16 >> chroma) + (chroma && !(half & 1)); x++) {
							int n = 16 >> chroma, before = bad;

							memset(OUT, 0x55, 384);
							s_ops[chroma][half][add](REF + (chroma ? 256 : 0) + y * n, OUT + (chroma ? 256 : 0),
										 DIFF + (chroma ? 256 : 0), x, n - y, y + (half >> 1));
							bad += wrong(chroma, half, add, x, y);
							for (i = chroma ? 0 : 256; i < (chroma ? 256 : 384); i++)
								bad += OUT[i] != 0x55; /* must not be touched */
							cases++;
							if (bad && !before)
								scr_printf("first wrong: %s %s %s x %d y %d round %d\n", chroma ? "chroma" : "luma",
									   s_names[half], add ? "add" : "put", x, y, round);
						}
		memset(OUT, 0x55, 384);
		_MPEG_intra_put(OUT, DIFF);
		for (i = 0; i < 384; i++)
			bad += OUT[i] != clamp(DIFF[i]);
	}
	scr_printf("MCTEST %d cases, %d wrong pixels: %s\n\ncycles:\n", cases, bad, bad ? "FAILED" : "OK");
	for (half = 0; half < 4; half++) {
		scr_printf("%4s", s_names[half]);
		for (i = 0; i < 4; i++) {
			int n = i >> 1 ? 8 : 16;

			t = cycles();
			for (round = 0; round < 1000; round++)
				s_ops[i >> 1][half][i & 1](REF + (i >> 1 ? 256 : 0) + 3 * n, OUT + (i >> 1 ? 256 : 0), DIFF + (i >> 1 ? 256 : 0), 5,
							  n - 3, 3 + (half >> 1));
			scr_printf("  %s %s %4u", i >> 1 ? "chroma" : "luma", i & 1 ? "add" : "put", (cycles() - t) / 1000);
		}
		scr_printf("\n");
	}
	t = cycles();
	for (round = 0; round < 1000; round++)
		_MPEG_intra_put(OUT, DIFF);
	scr_printf("intra %u\n", (cycles() - t) / 1000);
	SleepThread();
	return 0;
}
