#include "video.h"

#include <dma.h>
#include <dma_tags.h>
#include <draw.h>
#include <ee_regs.h>
#include <gif_tags.h>
#include <graph.h>
#include <gs_gp.h>
#include <gs_privileged.h>
#include <gs_psm.h>
#include <kernel.h>
#include <malloc.h>
#include <packet.h>
#include <stdio.h>
#include <string.h>

#include "libmpeg.h"

/* What a TV shows is 704 to 720 pixels wide and 480 (NTSC) or 576 (PAL) lines
   high. Two frame buffers, the video and the UI just fit into the 4 MB of video
   memory this way; PAL has to do with 512 lines and a smaller video. */
#define SCREEN_W 704
#define UI_X ((SCREEN_W - 2 * UI_W) / 2)
#define UI_Y ((s_height - 2 * UI_H) / 2)
#define UI_TBW 6 /* 8-bit textures need an even number here */

int video_vsync_sema = -1;

static framebuffer_t s_fb[2];
static zbuffer_t s_z;
static int s_pal, s_height, s_back = 1;
static int s_max_w, s_max_h;
static int s_video_vram, s_ui_vram, s_clut_vram;
static struct video_fit s_fit = {0, 0, 100, 100, 0, 0};
static int s_aspect;

static volatile int s_flip_pending = -1;
static int s_flip_sema = -1;

/* Decoder output and the DMA chain that uploads it. */
static u8 *s_rgba;
static u32 s_rgba_size;
static packet_t *s_upload, *s_ui_upload, *s_draw;
static int s_w, s_h, s_have_video;
static u8 *s_ui_pixels;
static int s_drawable; /* the video fits into its texture */


/* Current access unit, consumed by feed_ipu(). */
static const u8 *s_au;
static u32 s_au_qwc;
static int s_pad_left;
static s64 s_pts;

/* The decoder polls for a few more bits after the last macroblock. Give it
   end-of-sequence codes instead of declaring the stream finished too early. */
#define PAD_FEEDS 64
static u8 s_padding[128] __attribute__((aligned(64)));

static int vsync_handler(int cause)
{
	(void)cause;
	if (s_flip_pending >= 0) {
		framebuffer_t *fb = &s_fb[s_flip_pending];
		graph_set_framebuffer_filtered(fb->address, fb->width, fb->psm, 0, 0);
		s_flip_pending = -1;
		iSignalSema(s_flip_sema);
	}
	iSignalSema(video_vsync_sema);
	ExitHandler();
	return 0;
}

static int feed_ipu(void *arg)
{
	const u8 *src;
	u32 qwc;

	(void)arg;
	if (s_au_qwc) {
		src = s_au;
		qwc = s_au_qwc;
		s_au_qwc = 0;
	} else if (s_pad_left > 0) {
		s_pad_left--;
		src = s_padding;
		qwc = sizeof(s_padding) >> 4;
	} else {
		return 0;
	}
	while (*R_EE_D4_CHCR & 0x100)
		;
	*R_EE_D4_MADR = (u32)src & 0x1fffffff;
	*R_EE_D4_QWC = qwc;
	*R_EE_D4_CHCR = 0x101;
	return 1;
}

static void set_display(void)
{
	/* Centred on the same point as the BIOS and games. */
	int dx = (s_pal ? 1960 : 1932) - SCREEN_W * 2 + s_fit.x * 4;
	int dy = (s_pal ? 328 : 274) - s_height / 2 + s_fit.y;

	/* The second circuit reads one line further down, as a flicker filter. */
	*GS_REG_DISPLAY1 = GS_SET_DISPLAY(dx, dy, 3, 0, SCREEN_W * 4 - 1, s_height - 1);
	*GS_REG_DISPLAY2 = GS_SET_DISPLAY(dx, dy, 3, 0, SCREEN_W * 4 - 1, s_height - 2);
}

/* Build the chain that copies the decoder's 16x16 blocks into the texture. */
static void *on_sequence(void *arg, MPEGSequenceInfo *info)
{
	qword_t *q;
	int x, y;
	u8 *src;

	(void)arg;
	s_have_video = 0;
	s_w = info->m_Width;
	s_h = info->m_Height;
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	if ((u32)(s_w * s_h * 4) > s_rgba_size) { /* only happens in the speed test */
		free(s_rgba);
		s_rgba_size = s_w * s_h * 4;
		s_rgba = memalign(64, s_rgba_size);
		if (!s_rgba) {
			s_rgba_size = 0;
			return NULL;
		}
		memset(s_rgba, 0, s_rgba_size);
		SyncDCache(s_rgba, s_rgba + s_rgba_size);
	}
	s_drawable = s_w <= s_max_w && s_h <= s_max_h;
	if (!s_drawable)
		return s_rgba;

	src = s_rgba;
	q = s_upload->data;
	DMATAG_CNT(q, 3, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXREG(16, 16), GS_REG_TRXREG);
	q++;
	PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, s_video_vram >> 6, s_max_w >> 6, GS_PSM_32), GS_REG_BITBLTBUF);
	q++;
	for (y = 0; y < s_h; y += 16) {
		for (x = 0; x < s_w; x += 16, src += 1024) {
			DMATAG_CNT(q, 4, 0, 0, 0);
			q++;
			PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
			q++;
			PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, x, y, 0), GS_REG_TRXPOS);
			q++;
			PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
			q++;
			PACK_GIFTAG(q, GIF_SET_TAG(64, 1, 0, 0, 2, 0), 0);
			q++;
			DMATAG_REF(q, 64, (u32)src, 0, 0, 0);
			q++;
		}
	}
	DMATAG_END(q, 2, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(1, 1, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, 0, GS_REG_TEXFLUSH);
	q++;
	s_upload->qwc = q - s_upload->data;
	SyncDCache(s_upload->data, q);
	return s_rgba;
}

static void build_ui_upload(void)
{
	qword_t *q = s_ui_upload->data;

	DMATAG_CNT(q, 6, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(4, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, s_ui_vram >> 6, UI_TBW, GS_PSM_8), GS_REG_BITBLTBUF);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, 0, 0, 0), GS_REG_TRXPOS);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXREG(UI_W, UI_H), GS_REG_TRXREG);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(UI_W * UI_H / 16, 1, 0, 0, 2, 0), 0);
	q++;
	DMATAG_REF(q, UI_W * UI_H / 16, (u32)s_ui_pixels, 0, 0, 0);
	q++;
	DMATAG_END(q, 2, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(1, 1, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, 0, GS_REG_TEXFLUSH);
	q++;
	s_ui_upload->qwc = q - s_ui_upload->data;
	SyncDCache(s_ui_upload->data, q);
}

static void upload_clut(void)
{
	/* Only the first eight entries are used; they come first in any layout. */
	static u32 clut[16 * 16] __attribute__((aligned(64))) = {
		[COL_NONE] = 0x00000000, [COL_BACK] = 0x80201008, [COL_BAR] = 0x80683818, [COL_DIM] = 0x80606060,
		[COL_TEXT] = 0x80f8f8f8, [COL_TITLE] = 0x80f8c850, [COL_BAD] = 0x805050f8, [COL_GLASS] = 0x60180c04,
	};
	qword_t *q = s_draw->data;

	SyncDCache(clut, clut + 16 * 16);
	q = draw_texture_transfer(q, clut, 16, 16, GS_PSM_32, s_clut_vram, 64);
	q = draw_texture_flush(q);
	dma_channel_send_chain(DMA_CHANNEL_GIF, s_draw->data, q - s_draw->data, 0, 0);
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
}

int video_init(void)
{
	ee_sema_t sema;
	int i;

	s_pal = graph_get_region() == GRAPH_MODE_PAL;
	s_height = s_pal ? 512 : 480;
	s_max_w = s_pal ? 640 : 704;
	s_max_h = s_pal ? 448 : 480;

	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	video_vsync_sema = CreateSema(&sema);
	s_flip_sema = CreateSema(&sema);

	/* The buffers below are written by the CPU once and then only read or
	   written by DMA, so a single cache write-back is enough. */
	s_rgba_size = s_max_w * s_max_h * 4;
	s_rgba = memalign(64, s_rgba_size);
	s_ui_pixels = memalign(64, UI_W * UI_H);
	s_upload = packet_init(16 + 6 * (s_max_w / 16) * (s_max_h / 16), PACKET_NORMAL);
	s_ui_upload = packet_init(16, PACKET_NORMAL);
	s_draw = packet_init(64, PACKET_NORMAL);
	if (!s_rgba || !s_ui_pixels || !s_upload || !s_ui_upload || !s_draw)
		return -1;
	memset(s_rgba, 0, s_rgba_size);
	SyncDCache(s_rgba, s_rgba + s_rgba_size);

	for (i = 0; i < (int)sizeof(s_padding); i += 4) {
		s_padding[i + 2] = 1;
		s_padding[i + 3] = 0xb7;
	}
	SyncDCache(s_padding, s_padding + sizeof(s_padding));

	dma_channel_initialize(DMA_CHANNEL_GIF, NULL, 0);
	dma_channel_fast_waits(DMA_CHANNEL_GIF);

	for (i = 0; i < 2; i++) {
		s_fb[i].width = SCREEN_W;
		s_fb[i].height = s_height;
		s_fb[i].mask = 0;
		s_fb[i].psm = GS_PSM_32;
		s_fb[i].address = graph_vram_allocate(SCREEN_W, s_height, GS_PSM_32, GRAPH_ALIGN_PAGE);
	}
	memset(&s_z, 0, sizeof(s_z));
	s_video_vram = graph_vram_allocate(s_max_w, s_max_h, GS_PSM_32, GRAPH_ALIGN_PAGE);
	/* Rounded up to whole 128x64 pages, which is how the GS lays it out. */
	s_ui_vram = graph_vram_allocate(UI_TBW * 64, 256, GS_PSM_8, GRAPH_ALIGN_PAGE);
	s_clut_vram = graph_vram_allocate(64, 16, GS_PSM_32, GRAPH_ALIGN_BLOCK);
	if ((int)s_fb[1].address < 0 || s_video_vram < 0 || s_ui_vram < 0 || s_clut_vram < 0)
		return -1;
	build_ui_upload();

	upload_clut();

	graph_set_mode(GRAPH_MODE_INTERLACED, s_pal ? GRAPH_MODE_PAL : GRAPH_MODE_NTSC, GRAPH_MODE_FIELD, GRAPH_ENABLE);
	set_display();
	graph_set_bgcolor(0, 0, 0);
	graph_set_framebuffer_filtered(s_fb[0].address, SCREEN_W, GS_PSM_32, 0, 0);
	graph_enable_output();
	graph_add_vsync_handler(vsync_handler);

	MPEG_Initialize(feed_ipu, NULL, on_sequence, NULL, &s_pts);

	video_present(0, 0);
	video_present(0, 0);
	return 0;
}

void video_max(int *w, int *h)
{
	*w = s_max_w;
	*h = s_max_h;
}

void video_set_fit(const struct video_fit *fit, int aspect)
{
	s_aspect = aspect;
	if (memcmp(&s_fit, fit, sizeof(s_fit))) {
		s_fit = *fit;
		set_display();
	}
}

int video_refresh(void)
{
	return s_pal ? 50 : 60;
}

int video_decode(const u8 *data, u32 size, int show)
{
	u32 padded = (size + 15) & ~15;
	int ok;

	memset((u8 *)data + size, 0, padded - size);
	SyncDCache((void *)data, (void *)(data + padded));

	/* s_rgba may still be on its way to the GS. */
	if (show)
		dma_channel_wait(DMA_CHANNEL_GIF, 0);

	MPEG_BeginAccessUnit();
	s_au = data;
	s_au_qwc = padded >> 4;
	s_pad_left = PAD_FEEDS;
	ok = MPEG_DecodeAccessUnit(show ? s_rgba : NULL);
	if (ok && show && s_drawable) {
		s_have_video = 1;
		dma_channel_send_chain(DMA_CHANNEL_GIF, s_upload->data, s_upload->qwc, 0, 0);
	}
	return ok;
}

void video_set_ui(const u8 *canvas)
{
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	memcpy(s_ui_pixels, canvas, UI_W * UI_H);
	SyncDCache(s_ui_pixels, s_ui_pixels + UI_W * UI_H);
	dma_channel_send_chain(DMA_CHANNEL_GIF, s_ui_upload->data, s_ui_upload->qwc, 0, 0);
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
}

struct rect {
	int x, y, w, h;
};

/* The UI layer comes with a palette and is blended over what is there. */
static qword_t *sprite(qword_t *q, int ui, int w, int h, struct rect to)
{
	u64 tex = ui ? GS_SET_TEX0(s_ui_vram >> 6, UI_TBW, GS_PSM_8, draw_log2(w), draw_log2(h), 1, 1,
				   s_clut_vram >> 6, GS_PSM_32, 0, 0, 1)
		     : GS_SET_TEX0(s_video_vram >> 6, s_max_w >> 6, GS_PSM_32, draw_log2(w), draw_log2(h), 1, 1,
				   0, 0, 0, 0, 0);

	/* 0.5 texel inset stops the bilinear filter reading past the edge. */
	PACK_GIFTAG(q, GIF_SET_TAG(9, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, tex, GS_REG_TEX0_1);
	q++;
	PACK_GIFTAG(q, GS_SET_TEX1(1, 0, !ui, !ui, 0, 0, 0), GS_REG_TEX1_1);
	q++;
	/* Alpha test (skip alpha 0) for the UI layer only; depth test always passes. */
	PACK_GIFTAG(q, GS_SET_TEST(ui, 7, 0, 0, 0, 0, 1, 1), GS_REG_TEST_1);
	q++;
	PACK_GIFTAG(q, GS_SET_ALPHA(0, 1, 0, 1, 0), GS_REG_ALPHA_1);
	q++;
	PACK_GIFTAG(q, GS_SET_PRIM(6, 0, 1, 0, ui, 0, 1, 0, 0), GS_REG_PRIM);
	q++;
	PACK_GIFTAG(q, GS_SET_UV(8, 8), GS_REG_UV);
	q++;
	PACK_GIFTAG(q, GS_SET_XYZ((2048 + to.x) << 4, (2048 + to.y) << 4, 0), GS_REG_XYZ2);
	q++;
	PACK_GIFTAG(q, GS_SET_UV((w << 4) - 8, (h << 4) - 8), GS_REG_UV);
	q++;
	PACK_GIFTAG(q, GS_SET_XYZ((2048 + to.x + to.w) << 4, (2048 + to.y + to.h) << 4, 0), GS_REG_XYZ2);
	q++;
	return q;
}

/* Where the video goes on the screen. */
static struct rect video_rect(void)
{
	struct rect r = {0, 0, SCREEN_W * s_fit.w / 100, s_height * s_fit.h / 100};
	/* Proportions of the area above, as seen on the TV. */
	int area = (s_fit.tv43 ? 1333 : 1778) * s_fit.w / s_fit.h;

	if (s_aspect && !s_fit.fill) {
		/* Differences of up to 2% are not worth a black bar. */
		if (s_aspect * 50 > area * 51)
			r.h = r.h * area / s_aspect;
		else if (s_aspect * 51 < area * 50)
			r.w = r.w * s_aspect / area;
	}
	r.x = (SCREEN_W - r.w) / 2;
	r.y = (s_height - r.h) / 2;
	return r;
}

void video_present(int show_video, int show_ui)
{
	framebuffer_t *fb = &s_fb[s_back];
	qword_t *q = s_draw->data;
	struct rect to = video_rect();

	show_video = show_video && s_have_video;

	/* The back buffer is still on screen until the last flip has happened. */
	while (s_flip_pending >= 0)
		WaitSema(s_flip_sema);

	q = draw_setup_environment(q, 0, fb, &s_z);
	if (!show_video || to.w < SCREEN_W || to.h < s_height)
		q = draw_clear(q, 0, 0, 0, SCREEN_W, s_height, 0, 0, 0);
	if (show_video)
		q = sprite(q, 0, s_w, s_h, to);
	if (show_ui)
		q = sprite(q, 1, UI_W, UI_H, (struct rect){UI_X, UI_Y, 2 * UI_W, 2 * UI_H});
	q = draw_finish(q);

	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	dma_channel_send_normal(DMA_CHANNEL_GIF, s_draw->data, q - s_draw->data, 0, 0);
	draw_wait_finish();

	s_flip_pending = s_back;
	s_back ^= 1;
}
