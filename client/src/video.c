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
#include <syscallnr.h>
#include <timer.h>

#include "libmpeg.h"

/* Two frame buffers, the video and the UI have to share 4 MB of video memory.

   1080i: 960x540, shown twice as large, in 16 bits with dithering (24 bits would
   leave no room for the video). Both fields show the same 540 lines, so nothing
   flickers. The sync settings are those of gsKit, which OPL uses too.

   Otherwise: 704 pixels are what a TV shows, by 480 (NTSC) or 576 (PAL) lines.
   PAL has to do with 512 lines and smaller videos. */
#define PAGE 2048 /* the unit of buffer addresses here, in words */
#define PAGES 512
#define UI_TBW 8  /* 4-bit textures need an even number here */
#define UI_PAGES 12
#define MAX_STRIPS 16

int video_ui_w, video_ui_h;
int video_vsync_sema = -1;

static framebuffer_t s_fb[2];
static zbuffer_t s_z;
static enum video_mode s_mode;
static int s_pal, s_width, s_height, s_back = 1;
static int s_video_pages;
static int s_video_vram, s_ui_vram, s_clut_vram;
static struct video_fit s_fit = {0, 0, 100, 100, 0, 0};
static int s_aspect;

static volatile int s_flip_pending = -1;
static volatile u32 s_vsync_at; /* cpu_ticks() */
static int s_flip_sema = -1;

/* Decoder output and the DMA chain that uploads it. */
static u8 *s_rgba;
static u32 s_rgba_size;
static packet_t *s_upload, *s_ui_upload, *s_draw;
static int s_w, s_h, s_have_video;
static u8 *s_ui_pixels;
static int s_drawable; /* the video fits into its texture */
static int s_video16;  /* in 16 bits per pixel */

/* Current access unit, consumed by feed_ipu(). */
static const u8 *s_au;
static u32 s_au_qwc;
static int s_pad_left;
static s64 s_pts;

/* The decoder polls for a few more bits after the last macroblock. Give it
   end-of-sequence codes instead of declaring the stream finished too early. */
#define PAD_FEEDS 64
static u8 s_padding[128] __attribute__((aligned(64)));

static void show_buffer(const framebuffer_t *fb)
{
	if (s_mode == VIDEO_1080I)
		graph_set_framebuffer(1, fb->address, fb->width, fb->psm, 0, 0);
	else
		graph_set_framebuffer_filtered(fb->address, fb->width, fb->psm, 0, 0);
}

static int vsync_handler(int cause)
{
	(void)cause;
	s_vsync_at = cpu_ticks();
	if (s_flip_pending >= 0) {
		framebuffer_t *fb = &s_fb[s_flip_pending];
		show_buffer(fb);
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
	int dx = (s_pal ? 1960 : 1932) - s_width * 2 + s_fit.x * 4;
	int dy = (s_pal ? 328 : 274) - s_height / 2 + s_fit.y;

	if (s_mode == VIDEO_1080I) {
		int bios_x = 0, bios_y = 0, w, h;

		/* Later consoles know a correction for their video chip. */
		if (GetSyscallHandler(__NR__GetGsDxDyOffset))
			_GetGsDxDyOffset(0x51, &bios_x, &bios_y, &w, &h);
		dx = 236 + bios_x + s_fit.x * 4;
		dy = (38 + bios_y + s_fit.y * 2) & ~1; /* odd numbers would swap the fields */
		*GS_REG_DISPLAY2 = GS_SET_DISPLAY(dx, dy, 1, 0, 2 * s_width - 1, 2 * s_height - 1);
		return;
	}
	/* The second circuit reads one line further down, as a flicker filter. */
	*GS_REG_DISPLAY1 = GS_SET_DISPLAY(dx, dy, 3, 0, s_width * 4 - 1, s_height - 1);
	*GS_REG_DISPLAY2 = GS_SET_DISPLAY(dx, dy, 3, 0, s_width * 4 - 1, s_height - 2);
}

/* Video memory comes in pages of 64x32 pixels, or 64x64 with 16 bits. */
static int pages(int w, int h, int bits16)
{
	int lines = bits16 ? 64 : 32;

	return ((w + 63) / 64) * ((h + lines - 1) / lines);
}

/* The normal signal has no use for pictures that need 16 bits. */
int video_fits(int w, int h)
{
	return w <= 1008 && h <= 1008 && /* textures end at 1024 */
	       pages(w, h, s_mode == VIDEO_1080I) <= s_video_pages;
}

/* Build the chain that copies the decoder's 16x16 blocks into the texture. */
static void build_video_upload(void)
{
	qword_t *q;
	int x, y, block;
	u8 *src;

	s_drawable = s_w && video_fits(s_w, s_h);
	s_video16 = s_drawable && pages(s_w, s_h, 0) > s_video_pages;
	MPEG_SetOutput16(s_video16);
	if (!s_drawable)
		return;
	src = s_rgba;
	block = s_video16 ? 512 : 1024;
	q = s_upload->data;
	DMATAG_CNT(q, 3, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXREG(16, 16), GS_REG_TRXREG);
	q++;
	PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, s_video_vram >> 6, (s_w + 63) >> 6, s_video16 ? GS_PSM_16 : GS_PSM_32), GS_REG_BITBLTBUF);
	q++;
	for (y = 0; y < s_h; y += 16) {
		for (x = 0; x < s_w; x += 16, src += block) {
			DMATAG_CNT(q, 4, 0, 0, 0);
			q++;
			PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
			q++;
			PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, x, y, 0), GS_REG_TRXPOS);
			q++;
			PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
			q++;
			PACK_GIFTAG(q, GIF_SET_TAG(block / 16, 1, 0, 0, 2, 0), 0);
			q++;
			DMATAG_REF(q, block / 16, (u32)src, 0, 0, 0);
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
}

static void *on_sequence(void *arg, MPEGSequenceInfo *info)
{
	(void)arg;
	s_have_video = 0;
	s_w = info->m_Width;
	s_h = info->m_Height;
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	if ((u32)(s_w * s_h * 4) > s_rgba_size) { /* larger than anything this program asks for */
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
	build_video_upload();
	return s_rgba;
}

static void build_ui_upload(void)
{
	qword_t *q = s_ui_upload->data;

	DMATAG_CNT(q, 6, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(4, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, s_ui_vram >> 6, UI_TBW, GS_PSM_4), GS_REG_BITBLTBUF);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, 0, 0, 0), GS_REG_TRXPOS);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXREG(video_ui_w, video_ui_h), GS_REG_TRXREG);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(video_ui_w * video_ui_h / 32, 1, 0, 0, 2, 0), 0);
	q++;
	DMATAG_REF(q, video_ui_w * video_ui_h / 32, (u32)s_ui_pixels, 0, 0, 0);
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
	static u32 clut[16] __attribute__((aligned(64))) = {
		[COL_NONE] = 0x00000000, [COL_BACK] = 0x80201008, [COL_BAR] = 0x80683818, [COL_DIM] = 0x80606060,
		[COL_TEXT] = 0x80f8f8f8, [COL_TITLE] = 0x80f8c850, [COL_BAD] = 0x805050f8, [COL_GLASS] = 0x60180c04,
	};
	qword_t *q = s_draw->data;

	SyncDCache(clut, clut + 16);
	q = draw_texture_transfer(q, clut, 8, 2, GS_PSM_32, s_clut_vram, 64);
	q = draw_texture_flush(q);
	dma_channel_send_chain(DMA_CHANNEL_GIF, s_draw->data, q - s_draw->data, 0, 0);
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
}

/* Divides up the video memory and switches the signal. */
static void start_mode(enum video_mode mode)
{
	int i, page, buffer_pages;

	s_mode = mode;
	if (mode == VIDEO_1080I) {
		s_width = 960;
		s_height = 540;
		video_ui_w = 480;
		video_ui_h = 270;
		buffer_pages = pages(s_width, s_height, 1);
	} else {
		s_width = 704;
		s_height = s_pal ? 512 : 480;
		video_ui_w = 320;
		video_ui_h = 224;
		buffer_pages = pages(s_width, s_height, 0);
	}
	for (i = 0; i < 2; i++) {
		s_fb[i].width = s_width;
		s_fb[i].height = s_height;
		s_fb[i].mask = 0;
		s_fb[i].psm = mode == VIDEO_1080I ? GS_PSM_16S : GS_PSM_32;
		s_fb[i].address = i * buffer_pages * PAGE;
	}
	memset(&s_z, 0, sizeof(s_z));
	page = 2 * buffer_pages;
	s_ui_vram = page * PAGE;
	page += UI_PAGES;
	s_clut_vram = page++ * PAGE;
	s_video_vram = page * PAGE;
	s_video_pages = PAGES - page;
	s_have_video = 0;
	build_video_upload();
	build_ui_upload();

	if (mode == VIDEO_1080I) {
		graph_set_mode(GRAPH_MODE_INTERLACED, GRAPH_MODE_HDTV_1080I, GRAPH_MODE_FRAME, GRAPH_DISABLE);
		*GS_REG_SMODE2 = GS_SET_SMODE2(1, 1, 0); /* the BIOS gets this wrong */
	} else {
		graph_set_mode(GRAPH_MODE_INTERLACED, s_pal ? GRAPH_MODE_PAL : GRAPH_MODE_NTSC, GRAPH_MODE_FIELD, GRAPH_ENABLE);
	}
	upload_clut();
	set_display();
	graph_set_bgcolor(0, 0, 0);
	show_buffer(&s_fb[0]);
	s_back = 1;
}

int video_init(enum video_mode mode)
{
	ee_sema_t sema;
	int i;

	s_pal = graph_get_region() == GRAPH_MODE_PAL;

	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	video_vsync_sema = CreateSema(&sema);
	s_flip_sema = CreateSema(&sema);

	/* The buffers below are written by the CPU once and then only read or
	   written by DMA, so a single cache write-back is enough. */
	s_rgba_size = 960 * 544 * 4;
	s_rgba = memalign(64, s_rgba_size);
	s_ui_pixels = memalign(64, UI_MAX_W * UI_MAX_H / 2);
	s_upload = packet_init(16 + 6 * PAGES / 2 * 8, PACKET_NORMAL); /* eight blocks a page */
	s_ui_upload = packet_init(16, PACKET_NORMAL);
	s_draw = packet_init(128 + 4 * MAX_STRIPS, PACKET_NORMAL);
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

	start_mode(mode);
	graph_add_vsync_handler(vsync_handler);

	MPEG_Initialize(feed_ipu, NULL, on_sequence, NULL, &s_pts);

	video_present(0, 0, NULL);
	video_present(0, 0, NULL);
	graph_enable_output();
	return 0;
}

void video_set_mode(enum video_mode mode)
{
	if (mode == s_mode)
		return;
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	while (s_flip_pending >= 0)
		WaitSema(s_flip_sema);
	graph_disable_output();
	start_mode(mode);
	video_present(0, 0, NULL); /* what is in the memory now is not a picture */
	video_present(0, 0, NULL);
	graph_enable_output();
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
	return s_mode == VIDEO_SD && s_pal ? 50 : 60;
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
	u8 *out = s_ui_pixels;
	int x, y;

	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	for (y = 0; y < video_ui_h; y++, canvas += UI_MAX_W)
		for (x = 0; x < video_ui_w; x += 2)
			*out++ = canvas[x] | canvas[x + 1] << 4;
	SyncDCache(s_ui_pixels, out);
	dma_channel_send_chain(DMA_CHANNEL_GIF, s_ui_upload->data, s_ui_upload->qwc, 0, 0);
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
}

struct rect {
	int x, y, w, h;
};

/* The UI layer comes with a palette and is blended over what is there. The
   video starts at line `top` and is drawn in strips as wide as a page of its texture, because the GS is
   slow when every line crosses many pages. */
static qword_t *sprite(qword_t *q, int ui, int w, int h, int top, struct rect to)
{
	u64 tex = ui ? GS_SET_TEX0(s_ui_vram >> 6, UI_TBW, GS_PSM_4, draw_log2(w), draw_log2(h), 1, 1,
				   s_clut_vram >> 6, GS_PSM_32, 0, 0, 1)
		     : GS_SET_TEX0(s_video_vram >> 6, (w + 63) >> 6, s_video16 ? GS_PSM_16 : GS_PSM_32, draw_log2(w), draw_log2(h), 1, 1,
				   0, 0, 0, 0, 0);
	int i, n = ui ? 1 : (w + 63) / 64;

	PACK_GIFTAG(q, GIF_SET_TAG(6 + 4 * n, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, tex, GS_REG_TEX0_1);
	q++;
	PACK_GIFTAG(q, GS_SET_TEX1(1, 0, !ui, !ui, 0, 0, 0), GS_REG_TEX1_1);
	q++;
	/* Stops the bilinear filter at the edge of the picture. */
	PACK_GIFTAG(q, GS_SET_CLAMP(2, 2, 0, w - 1, top, top + h - 1), GS_REG_CLAMP_1);
	q++;
	/* Alpha test (skip alpha 0) for the UI layer only; depth test always passes. */
	PACK_GIFTAG(q, GS_SET_TEST(ui, 7, 0, 0, 0, 0, 1, 1), GS_REG_TEST_1);
	q++;
	PACK_GIFTAG(q, GS_SET_ALPHA(0, 1, 0, 1, 0), GS_REG_ALPHA_1);
	q++;
	PACK_GIFTAG(q, GS_SET_PRIM(6, 0, 1, 0, ui, 0, 1, 0, 0), GS_REG_PRIM);
	q++;
	for (i = 0; i < n; i++) {
		int a = to.w * i / n, b = to.w * (i + 1) / n;

		/* Pixel centres are mapped to where they belong in the texture. */
		PACK_GIFTAG(q, GS_SET_UV((2 * a + 1) * w * 8 / to.w, top * 16 + h * 8 / to.h), GS_REG_UV);
		q++;
		PACK_GIFTAG(q, GS_SET_XYZ((2048 + to.x + a) << 4, (2048 + to.y) << 4, 0), GS_REG_XYZ2);
		q++;
		PACK_GIFTAG(q, GS_SET_UV((2 * b + 1) * w * 8 / to.w, top * 16 + (2 * to.h + 1) * h * 8 / to.h), GS_REG_UV);
		q++;
		PACK_GIFTAG(q, GS_SET_XYZ((2048 + to.x + b) << 4, (2048 + to.y + to.h) << 4, 0), GS_REG_XYZ2);
		q++;
	}
	return q;
}

/* Where the video goes on the screen. */
static struct rect video_rect(void)
{
	struct rect r = {0, 0, s_width * s_fit.w / 100, s_height * s_fit.h / 100};
	/* Proportions of the area above, as seen on the TV. */
	int area = (s_fit.tv43 ? 1333 : 1778) * s_fit.w / s_fit.h;

	if (s_aspect && !s_fit.fill) {
		/* Differences of up to 2% are not worth a black bar. */
		if (s_aspect * 50 > area * 51)
			r.h = r.h * area / s_aspect;
		else if (s_aspect * 51 < area * 50)
			r.w = r.w * s_aspect / area;
	}
	/* Extreme proportions must not divide by zero later on. */
	r.w = r.w < 16 ? 16 : r.w;
	r.h = r.h < 16 ? 16 : r.h;
	r.x = (s_width - r.w) / 2;
	r.y = (s_height - r.h) / 2;
	return r;
}

void video_present(int show_video, int show_ui, struct video_timing *timing)
{
	u32 wait = cpu_ticks();
	int enabled;
	framebuffer_t *fb = &s_fb[s_back];
	qword_t *q = s_draw->data;
	struct rect to = video_rect();
	int exact;

	show_video = show_video && s_have_video;
	/* 960x544 on 960x540: leave out four lines rather than blur all of them. The
	   pixels then arrive unchanged, and already dithered if they have 16 bits. */
	exact = show_video && to.w == s_w && s_h >= to.h && s_h - to.h <= 4;

	/* The back buffer is still on screen until the last flip has happened. */
	while (s_flip_pending >= 0)
		WaitSema(s_flip_sema);
	wait = cpu_ticks() - wait;

	q = draw_setup_environment(q, 0, fb, &s_z);
	if (fb->psm == GS_PSM_16S) {
		PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
		q++;
		PACK_GIFTAG(q, 0x6071243571603524ull, GS_REG_DIMX); /* -4 to 3; GS_SET_DIMX loses bits */
		q++;
		PACK_GIFTAG(q, GS_SET_DTHE(!(exact && s_video16)), GS_REG_DTHE);
		q++;
	}
	if (!show_video || to.w < s_width || to.h < s_height)
		q = draw_clear(q, 0, 0, 0, s_width, s_height, 0, 0, 0);
	if (show_video)
		q = sprite(q, 0, s_w, exact ? to.h : s_h, exact ? (s_h - to.h) / 2 : 0, to);
	if (show_ui)
		q = sprite(q, 1, video_ui_w, video_ui_h, 0, (struct rect){(s_width - 2 * video_ui_w) / 2, (s_height - 2 * video_ui_h) / 2,
							 2 * video_ui_w, 2 * video_ui_h});
	q = draw_finish(q);

	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	dma_channel_send_normal(DMA_CHANNEL_GIF, s_draw->data, q - s_draw->data, 0, 0);
	draw_wait_finish();

	enabled = DIntr();
	s_flip_pending = s_back;
	if (timing) {
		timing->done = cpu_ticks();
		timing->waited = wait;
		timing->vsync = s_vsync_at;
	}
	if (enabled)
		EIntr();
	s_back ^= 1;
}
