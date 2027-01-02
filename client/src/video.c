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
#include <math.h>
#include <packet.h>
#include <stdio.h>
#include <string.h>
#include <syscallnr.h>
#include <timer.h>

#include "libmpeg.h"

/* Two frame buffers, the video and the UI have to share 4 MB of video memory.

   1080i: 960x540, shown twice as large, in 16 bits with dithering (24 bits would
   not fit twice). Both fields show the same 540 lines, so nothing
   flickers. The sync settings are those of gsKit, which OPL uses too.

   Otherwise: 704 pixels are what a TV shows, by 480 (NTSC) or 576 (PAL) lines.
   PAL has to do with 512 lines.

   The video stays as the decoder leaves it: brightness (Y) in full and colours (Cb
   and Cr) in half the resolution, 8 bits each. The GS makes RGB of that while it
   draws: palettes turn the three into what they add to or take away from red,
   green and blue, and five layers on top of each other are the picture. The IPU
   could do it, but is busy for a third longer with every picture, and its output
   takes 2.7 times the memory. */
#define PAGE 2048 /* the unit of buffer addresses here, in words */
#define PAGES 512
#define UI_PAGES 15 /* for a box of UI_BOX_W x UI_BOX_H; menus use the memory of the video */
#define STRIP 64
#define BAND 192 /* lines drawn at a time in 1080i, because they have to be converted */
#define BAND_SD 64
#define MAX_MB 63 /* textures end at 1024 */
#define PART_ROWS 4 /* of macroblocks that are sent to the GS at a time */
#define MAX_PARTS ((MAX_MB + PART_ROWS - 1) / PART_ROWS)

int video_ui_w, video_ui_h;
int video_vsync_sema = -1;
volatile u32 video_early;

static framebuffer_t s_fb[2];
static zbuffer_t s_z;
static enum video_mode s_mode;
static int s_pal, s_width, s_height, s_back = 1;
static int s_video_pages;
static int s_video_vram, s_ui_vram, s_clut_vram, s_band_vram;
static struct video_fit s_fit = {0, 0, 100, 100, 0, 0};
static int s_aspect;

static volatile int s_flip_pending = -1;
static volatile u32 s_drawing; /* number of the picture that the GS works on, or 0 */
static volatile u32 s_vsync_at; /* cpu_ticks() */
static volatile u32 s_frames;   /* vertical blanks so far */
static int s_flip_sema = -1;

/* DMA chains for each of the two pictures that the decoder writes in turn. There is one
   for every few rows, so that they can go to the GS while the rest is being decoded. */
static struct upload {
	const void *frame;
	packet_t *chain;
	qword_t *first[MAX_PARTS], *last[MAX_PARTS]; /* tags of each part */
} s_upload[2];
static int s_show;             /* the picture being decoded will be shown */
static const void *s_partial;  /* of this one, */
static int s_parts;            /* so many parts have been sent */
static packet_t *s_ui_upload, *s_draw;
static int s_w, s_h, s_have_video;
static const void *s_fresh; /* decoded, but not uploaded yet */
static const void *s_sent;  /* uploaded last */
static struct {
	int vram, tbw, x, y, w, h, menu;
} s_ui; /* the UI layer */
static int s_drawable; /* the video fits into its textures */

/* Current access unit, consumed by feed_ipu(). */
static const u8 *s_au;
static u32 s_au_size, s_au_fed; /* bytes; the IPU gets all of it in the end, filled up to 16 */
static video_wait s_wait;
static void *s_wait_arg;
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

/* The GS draws from top to bottom and says after each band how far it is. A band takes
   it 0.6 ms (1080i: 2 ms), and the TV 2 ms (5.7 ms) plus the time before the first one.
   So as soon as one is ready, the TV will not catch up with the GS any more. */
#define LABEL(picture, bands) ((picture) << 8 | (bands))

static int drawn(void)
{
	return *GS_REG_CSR & 2;
}

static int showable(void)
{
	u32 label = *GS_REG_SIGLBLID >> 32;

	return drawn() || (label >> 8 == s_drawing && label & 255);
}

/* Nothing may touch what the GS reads from, or the sign that it has finished, before. */
static void wait_drawn(void)
{
	while (s_drawing && !drawn())
		;
	s_drawing = 0;
}

static int vsync_handler(int cause)
{
	(void)cause;
	s_frames++;
	s_vsync_at = cpu_ticks();
	if (s_flip_pending >= 0 && showable()) {
		framebuffer_t *fb = &s_fb[s_flip_pending];

		video_early += !drawn();
		show_buffer(fb);
		s_flip_pending = -1;
		iSignalSema(s_flip_sema);
	}
	iSignalSema(video_vsync_sema);
	ExitHandler();
	return 0;
}

/* Adds everything up to byte `end` to what the IPU gets. */
static void feed_more(u32 end)
{
	u32 enabler, madr, qwc;
	int enabled;

	if (end >= s_au_size) {
		for (end = s_au_size; end & 15; end++)
			*(volatile u8 *)((u32)&s_au[end] | 0x20000000) = 0;
		__asm__ __volatile__("sync.l");
	}
	end &= ~15;
	if (end <= s_au_fed)
		return;
	/* The channel may still be busy, and can only be changed while it stands still. */
	enabled = DIntr();
	enabler = *R_EE_D_ENABLER;
	*R_EE_D_ENABLEW = enabler | 0x10000;
	__asm__ __volatile__("sync.l");
	*R_EE_D4_CHCR &= ~0x100;
	qwc = *R_EE_D4_QWC;
	madr = qwc ? *R_EE_D4_MADR : (u32)(s_au + s_au_fed) & 0x1fffffff;
	*R_EE_D_ENABLEW = enabler;
	*R_EE_D4_MADR = madr;
	*R_EE_D4_QWC = qwc + (end - s_au_fed) / 16;
	*R_EE_D4_CHCR = 0x101;
	if (enabled)
		EIntr();
	s_au_fed = end;
}

static int all_fed(void)
{
	return s_au_fed >= s_au_size;
}

/* The IPU must never run out of data within a slice: the next bits are read before it
   is idle, see libmpeg. So each one begins when the one after it has, too. */
static int s_fed_slices;

static int gate(int slice)
{
	int n, waited = 0;

	if (all_fed() || slice < s_fed_slices)
		return 1;
	n = s_wait(s_wait_arg, slice + 1, &waited);
	if (n < 0)
		return 0;
	s_fed_slices = slice + 1;
	feed_more(n);
	return waited ? 2 : 1;
}

static int feed_ipu(void *arg)
{
	const u8 *src;
	u32 qwc;

	(void)arg;
	if (!all_fed()) { /* only if the slices are not what they should be */
		if (!gate(s_fed_slices))
			return 0;
		return 1;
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

/* The same for 8 bits per pixel, where a page has 128x64. */
static int pages8(int w, int h)
{
	return (w + 127) / 128 * ((h + 63) / 64);
}

int video_fits(int w, int h)
{
	return w <= MAX_MB * 16 && h <= MAX_MB * 16 && pages8(w, h) + 2 * pages8(w / 2, h / 2) <= s_video_pages;
}

static int plane_vram(int plane)
{
	return s_video_vram + (plane ? pages8(s_w, s_h) + (plane - 1) * pages8(s_w / 2, s_h / 2) : 0) * PAGE;
}

/* Build the chains that gather the three planes from the decoder's macroblocks, in
   columns as wide as one of them. */
static void build_video_upload(struct upload *u, const u8 *frame)
{
	qword_t *q = u->chain->data;
	int part, plane, x, y;

	for (part = 0; part * PART_ROWS < s_h / 16; part++) {
		int row = part * PART_ROWS, rows = s_h / 16 - row < PART_ROWS ? s_h / 16 - row : PART_ROWS;

		u->first[part] = q;
		for (plane = 0; plane < 3; plane++) {
			int size = plane ? 8 : 16, offset = plane ? 192 + 64 * plane : 0, qwc = size * size / 16;
			int w = s_w / 16 * size;

			DMATAG_CNT(q, 3, 0, 0, 0);
			q++;
			PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
			q++;
			PACK_GIFTAG(q, GS_SET_TRXREG(size, rows * size), GS_REG_TRXREG);
			q++;
			PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, plane_vram(plane) >> 6, (w + 127) / 128 * 2, GS_PSM_8), GS_REG_BITBLTBUF);
			q++;
			for (x = 0; x < s_w / 16; x++) {
				DMATAG_CNT(q, 4, 0, 0, 0);
				q++;
				PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
				q++;
				PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, x * size, row * size, 0), GS_REG_TRXPOS);
				q++;
				PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
				q++;
				PACK_GIFTAG(q, GIF_SET_TAG(rows * qwc, 1, 0, 0, 2, 0), 0);
				q++;
				for (y = row; y < row + rows; y++) {
					DMATAG_REF(q, qwc, (u32)(frame + (y * (s_w / 16) + x) * 384 + offset), 0, 0, 0);
					q++;
				}
			}
		}
		u->last[part] = q; /* see send_parts() */
		DMATAG_END(q, 0, 0, 0, 0);
		q++;
	}
	u->frame = frame;
	SyncDCache(u->chain->data, q);
}

#define UPLOAD_QWC (MAX_PARTS * (3 * (4 + MAX_MB * (5 + PART_ROWS)) + 1))

static struct upload *video_upload(const void *frame)
{
	struct upload *u = &s_upload[s_upload[0].frame && s_upload[0].frame != frame];

	if (u->frame != frame)
		build_video_upload(u, frame);
	return u;
}

static int video_parts(void)
{
	return (s_h / 16 + PART_ROWS - 1) / PART_ROWS;
}

/* Sends parts `from` to `to` of a picture, and then what is at `next`, if anything. The
   channel must be idle. */
static void send_parts(const struct upload *u, int from, int to, const qword_t *next)
{
	for (; from < to; to--) {
		/* not through the cache */
		volatile u64 *tag = (volatile u64 *)((u32)u->last[to - 1] | 0x20000000);

		*tag = next ? DMATAG(0, 0, DMA_TAG_NEXT, 0, (u32)next, 0) : DMATAG(0, 0, DMA_TAG_END, 0, 0, 0);
		next = u->first[to - 1];
	}
	dma_channel_send_chain(DMA_CHANNEL_GIF, (void *)next, 1, 0, 0);
}

/* The decoder has finished the first `rows` rows. The GS does everything in order, so
   it does not matter if it still draws the picture before. */
static void on_progress(const void *frame, int rows)
{
	int ready = rows >= s_h / 16 ? video_parts() : rows / PART_ROWS;

	if (!s_show || !s_drawable)
		return;
	if (s_partial != frame) {
		s_partial = frame;
		s_parts = 0;
	}
	if (ready <= s_parts || *R_EE_D2_CHCR & 0x100)
		return;
	__asm__ __volatile__("sync.l");
	send_parts(video_upload(frame), s_parts, ready, NULL);
	s_parts = ready;
	s_sent = frame;
}

static void forget_video(void)
{
	s_have_video = 0;
	s_fresh = s_sent = NULL;
	s_upload[0].frame = s_upload[1].frame = NULL;
	s_partial = NULL;
	s_drawable = s_w && video_fits(s_w, s_h);
}

static void *on_sequence(void *arg, MPEGSequenceInfo *info)
{
	(void)arg;
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	s_w = info->m_Width;
	s_h = info->m_Height;
	forget_video();
	return &s_w; /* anything but NULL */
}

static void upload_ui(const u8 *canvas)
{
	qword_t *q = s_ui_upload->data;
	int qwc = s_ui.w * s_ui.h / 16;

	if (!qwc)
		return;
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	SyncDCache((void *)canvas, (void *)(canvas + qwc * 16));
	DMATAG_CNT(q, 6, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(4, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, s_ui.vram >> 6, s_ui.tbw, GS_PSM_8), GS_REG_BITBLTBUF);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, 0, 0, 0), GS_REG_TRXPOS);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXREG(s_ui.w, s_ui.h), GS_REG_TRXREG);
	q++;
	PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(qwc, 1, 0, 0, 2, 0), 0);
	q++;
	DMATAG_REF(q, qwc, (u32)canvas, 0, 0, 0);
	q++;
	DMATAG_END(q, 2, 0, 0, 0);
	q++;
	PACK_GIFTAG(q, GIF_SET_TAG(1, 1, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	PACK_GIFTAG(q, 0, GS_REG_TEXFLUSH);
	q++;
	s_ui_upload->qwc = q - s_ui_upload->data;
	SyncDCache(s_ui_upload->data, q);
	dma_channel_send_chain(DMA_CHANNEL_GIF, s_ui_upload->data, s_ui_upload->qwc, 0, 0);
	dma_channel_wait(DMA_CHANNEL_GIF, 0);
}

/* The layers of the video. BT.601, like what the IPU does. */
enum { LAYER_Y, LAYER_CB_ADD, LAYER_CR_ADD, LAYER_CB_SUB, LAYER_CR_SUB, LAYERS };

static int clut_vram(int layer)
{
	return s_clut_vram + 4 * (1 + layer) * 64; /* after the one of the UI */
}

/* The order that the GS wants the 256 colours in. */
static int clut_place(int i)
{
	return (i & ~0x18) | (i & 8) << 1 | (i & 16) >> 1;
}

static void upload_video_cluts(void)
{
	static u32 clut[256] __attribute__((aligned(64)));
	int layer, i, k;

	for (layer = 0; layer < LAYERS; layer++) {
		qword_t *q = s_draw->data;

		for (i = 0; i < 256; i++) {
			int c = i - 128, rgb[3] = {0, 0, 0};
			u32 v = 0x80;

			if (layer == LAYER_Y)
				rgb[0] = rgb[1] = rgb[2] = (i - 16) * 1164;
			else if (layer == LAYER_CB_ADD || layer == LAYER_CB_SUB)
				rgb[1] = c * -391, rgb[2] = c * 2018;
			else
				rgb[0] = c * 1596, rgb[1] = c * -813;
			for (k = 2; k >= 0; k--) {
				int x = layer >= LAYER_CB_SUB ? -rgb[k] : rgb[k];
				x = x < 0 ? 0 : (x + 500) / 1000;
				v = v << 8 | (x > 255 ? 255 : x);
			}
			clut[clut_place(i)] = v;
		}
		SyncDCache(clut, clut + 256);
		q = draw_texture_transfer(q, clut, 16, 16, GS_PSM_32, clut_vram(layer), 64);
		q = draw_texture_flush(q);
		dma_channel_send_chain(DMA_CHANNEL_GIF, s_draw->data, q - s_draw->data, 0, 0);
		dma_channel_wait(DMA_CHANNEL_GIF, 0);
	}
}

/* Every ground with every colour on it, in eight steps. */
static void upload_clut(void)
{
	/* red, green, blue, and 128 for opaque */
	static const u8 grounds[4][4] = {{16, 24, 64, 0}, {16, 24, 64, 100}, {32, 92, 224, 128}, {44, 56, 108, 128}};
	static const u8 colors[8][4] = {
		[COL_TEXT] = {244, 247, 255, 128}, [COL_DIM] = {158, 172, 216, 128}, [COL_TITLE] = {112, 196, 255, 128},
		[COL_BAD] = {255, 112, 112, 128}, [COL_GOOD] = {104, 226, 158, 128}, [COL_PANEL] = {16, 24, 64, 100},
		[COL_SELECT] = {32, 92, 224, 128}, [COL_PINK] = {244, 142, 208, 128},
	};
	static u32 clut[256] __attribute__((aligned(64)));
	qword_t *q = s_draw->data;
	int i, k;

	for (i = 0; i < 256; i++) {
		const u8 *g = grounds[i >> 6], *c = colors[i >> 3 & 7];
		int cover = i & 7, a = g[3] * (7 - cover) + c[3] * cover;
		u32 v = a / 7;

		for (k = 2; k >= 0; k--) /* whatever is transparent has no say in the colour */
			v = v << 8 | (a ? (g[k] * g[3] * (7 - cover) + c[k] * c[3] * cover) / a : 0);
		clut[clut_place(i)] = v;
	}
	SyncDCache(clut, clut + 256);
	q = draw_texture_transfer(q, clut, 16, 16, GS_PSM_32, s_clut_vram, 64);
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
		buffer_pages = pages(s_width, s_height, 1);
	} else {
		s_width = 704;
		s_height = s_pal ? 512 : 480;
		buffer_pages = pages(s_width, s_height, 0);
	}
	video_ui_w = s_width;
	video_ui_h = s_height;
	memset(&s_ui, 0, sizeof(s_ui));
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
	s_band_vram = page * PAGE;
	if (mode == VIDEO_1080I)
		page += pages(s_width, BAND, 0);
	s_video_vram = page * PAGE;
	s_video_pages = PAGES - page;
	forget_video();

	if (mode == VIDEO_1080I) {
		graph_set_mode(GRAPH_MODE_INTERLACED, GRAPH_MODE_HDTV_1080I, GRAPH_MODE_FRAME, GRAPH_DISABLE);
		*GS_REG_SMODE2 = GS_SET_SMODE2(1, 1, 0); /* the BIOS gets this wrong */
	} else {
		graph_set_mode(GRAPH_MODE_INTERLACED, s_pal ? GRAPH_MODE_PAL : GRAPH_MODE_NTSC, GRAPH_MODE_FIELD, GRAPH_ENABLE);
	}
	upload_clut();
	upload_video_cluts();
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
	s_upload[0].chain = packet_init(UPLOAD_QWC, PACKET_NORMAL);
	s_upload[1].chain = packet_init(UPLOAD_QWC, PACKET_NORMAL);
	s_ui_upload = packet_init(16, PACKET_NORMAL);
	s_draw = packet_init(4096, PACKET_NORMAL);
	if (!s_upload[0].chain || !s_upload[1].chain || !s_ui_upload || !s_draw)
		return -1;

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
	MPEG_SetProgress(on_progress);
	MPEG_SetGate(gate);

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
	wait_drawn();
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

int video_decode(const u8 *data, u32 size, int show, video_wait wait, void *arg)
{
	int ok;

	if (!wait)
		SyncDCache((void *)data, (void *)(data + size + 15));

	/* The picture before the last one should be with the GS long since. */
	if (s_sent && s_sent == MPEG_Frame(1))
		dma_channel_wait(DMA_CHANNEL_GIF, 0);

	MPEG_BeginAccessUnit();
	s_au = data;
	s_au_size = size;
	s_au_fed = 0;
	s_wait = wait;
	s_wait_arg = arg;
	s_fed_slices = 0;
	s_pad_left = PAD_FEEDS;
	s_show = show;
	s_partial = NULL;
	if (!wait)
		feed_more(size);
	else if (!gate(1)) /* with the headers */
		return 0;
	ok = MPEG_DecodeAccessUnit();
	if (ok && show && s_drawable) {
		s_have_video = 1;
		s_fresh = MPEG_Frame(0);
	}
	return ok;
}

void video_set_menu(const u8 *canvas)
{
	/* in place of the video, which needs more */
	s_have_video = 0;
	s_fresh = s_sent = s_partial = NULL;
	s_ui.vram = s_video_vram;
	s_ui.tbw = (video_ui_w + 127) / 128 * 2;
	s_ui.x = s_ui.y = 0;
	s_ui.w = video_ui_w;
	s_ui.h = video_ui_h;
	s_ui.menu = 1;
	upload_ui(canvas);
}

void video_set_box(const u8 *canvas, int w, int h)
{
	s_ui.vram = s_ui_vram;
	s_ui.tbw = UI_BOX_W / 64;
	s_ui.x = UI_BOX_X;
	s_ui.y = UI_BOX_Y;
	s_ui.w = w;
	s_ui.h = h;
	s_ui.menu = 0;
	upload_ui(canvas);
}

struct rect {
	int x, y, w, h;
};

static qword_t *reg(qword_t *q, int address, u64 value)
{
	PACK_GIFTAG(q, value, address);
	return q + 1;
}

/* A texture, or a part of it. Everything but the address is in pixels. */
struct picture {
	int vram, tbw, psm, clut;
	int w, h, top;
	int smooth;
};

/* Draws lines `from` to `to` of what fills `r`, in strips, because the GS is slow when
   every line crosses many pages. `blend` is a value for ALPHA_1, or 0. */
static qword_t *draw_picture(qword_t *q, const struct picture *p, struct rect r, int from, int to, int ui, u64 blend)
{
	int i, n = (r.w + STRIP - 1) / STRIP;
	/* Without the filter, stay away from the border between two pixels. */
	int u = p->smooth ? 0 : -4, v = p->top * 16 + u;

	PACK_GIFTAG(q, GIF_SET_TAG(6 + 4 * n, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	q = reg(q, GS_REG_TEX0_1, GS_SET_TEX0(p->vram >> 6, p->tbw, p->psm, draw_log2(p->w), draw_log2(p->top + p->h), 1, 1,
					      p->clut >> 6, GS_PSM_32, 0, 0, p->clut != 0));
	q = reg(q, GS_REG_TEX1_1, GS_SET_TEX1(1, 0, p->smooth, p->smooth, 0, 0, 0));
	/* Stops the bilinear filter at the edge of the picture. */
	q = reg(q, GS_REG_CLAMP_1, p->smooth ? GS_SET_CLAMP(2, 2, 0, p->w - 1, p->top, p->top + p->h - 1) : GS_SET_CLAMP(1, 1, 0, 0, 0, 0));
	/* Alpha test (skip alpha 0) for the UI layer only; depth test always passes. */
	q = reg(q, GS_REG_TEST_1, GS_SET_TEST(ui, 7, 0, 0, 0, 0, 1, 1));
	q = reg(q, GS_REG_ALPHA_1, blend);
	q = reg(q, GS_REG_PRIM, GS_SET_PRIM(6, 0, 1, 0, blend != 0, 0, 1, 0, 0));
	for (i = 0; i < n; i++) {
		int a = r.w * i / n, b = r.w * (i + 1) / n;

		/* Pixel centres are mapped to where they belong in the texture. */
		q = reg(q, GS_REG_UV, GS_SET_UV((2 * a + 1) * p->w * 8 / r.w + u, (2 * from + 1) * p->h * 8 / r.h + v));
		q = reg(q, GS_REG_XYZ2, GS_SET_XYZ((2048 + r.x + a) << 4, (2048 + r.y + from) << 4, 0));
		q = reg(q, GS_REG_UV, GS_SET_UV((2 * b + 1) * p->w * 8 / r.w + u, (2 * to + 1) * p->h * 8 / r.h + v));
		q = reg(q, GS_REG_XYZ2, GS_SET_XYZ((2048 + r.x + b) << 4, (2048 + r.y + to) << 4, 0));
	}
	return q;
}

/* Lines `from` to `to` of the video. `top` is its first line to show, `h` how many. */
static qword_t *draw_layers(qword_t *q, int top, int h, struct rect r, int from, int to)
{
	static const u8 planes[LAYERS] = {0, 1, 2, 1, 2};
	int i;

	for (i = 0; i < LAYERS; i++) {
		int half = i != LAYER_Y, w = s_w >> half;
		struct picture p = {plane_vram(planes[i]), (w + 127) / 128 * 2, GS_PSM_8, clut_vram(i), w, h >> half, top >> half, 1};

		/* what is there, plus or minus this */
		q = draw_picture(q, &p, r, from, to, 0, !half ? 0 : i < LAYER_CB_SUB ? GS_SET_ALPHA(0, 2, 2, 1, 128) : GS_SET_ALPHA(2, 0, 2, 1, 128));
	}
	return q;
}

/* Makes line `y` of the following go to the top of `vram`, and only columns `x` to
   `x` + `w` of it. */
static qword_t *draw_to(qword_t *q, int vram, int psm, int y, int h, int x, int w)
{
	PACK_GIFTAG(q, GIF_SET_TAG(4, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	q = reg(q, GS_REG_TEXFLUSH, 0);
	q = reg(q, GS_REG_FRAME_1, GS_SET_FRAME(vram >> 11, (s_width + 63) / 64, psm, 0));
	q = reg(q, GS_REG_XYOFFSET_1, GS_SET_XYOFFSET(2048 << 4, (2048 + y) << 4));
	return reg(q, GS_REG_SCISSOR_1, GS_SET_SCISSOR(x, x + w - 1, 0, h - 1));
}

/* Lines `y` to `y` + `n` of the screen. */
static qword_t *draw_video(qword_t *q, const framebuffer_t *fb, struct rect r, int y, int n)
{
	/* 960x544 on 960x540: leave out four lines rather than blur all of them. */
	int exact = r.w == s_w && s_h >= r.h && s_h - r.h <= 4 && !((s_h - r.h) & 3);
	int h = exact ? r.h : s_h, top = (s_h - h) / 2;
	int from = y > r.y ? y - r.y : 0, to = y + n < r.y + r.h ? y + n - r.y : r.h;
	struct picture band = {s_band_vram, (s_width + 63) / 64, GS_PSM_32, 0, s_width, n, 0, 0};

	if (from >= to)
		return q;
	if (fb->psm == GS_PSM_32)
		return draw_layers(q, top, h, r, from, to);
	/* Layers in 16 bits would add up their errors. */
	q = draw_to(q, s_band_vram, GS_PSM_32, y, n, 0, s_width);
	q = draw_layers(q, top, h, r, from, to);
	/* Next to a narrow picture, the band has what was there before. */
	q = draw_to(q, fb->address, fb->psm, 0, s_height, r.x, r.w);
	q = draw_picture(q, &band, (struct rect){0, y, s_width, n}, r.y + from - y, r.y + to - y, 0, 0);
	return draw_to(q, fb->address, fb->psm, 0, s_height, 0, s_width);
}

static qword_t *draw_ui(qword_t *q, int y, int n)
{
	struct picture ui = {s_ui.vram, s_ui.tbw, GS_PSM_8, s_clut_vram, s_ui.w, s_ui.h, 0, 0};
	struct rect r = {s_ui.x, s_ui.y, s_ui.w, s_ui.h};
	int from = y > r.y ? y - r.y : 0, to = y + n < r.y + r.h ? y + n - r.y : r.h;

	return from < to ? draw_picture(q, &ui, r, from, to, 1, GS_SET_ALPHA(0, 1, 0, 1, 0)) : q;
}

static qword_t *vertex(qword_t *q, int x, int y, u32 rgb, int alpha)
{
	q = reg(q, GS_REG_RGBAQ, GS_SET_RGBAQ(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255, alpha, 0x3f800000));
	return reg(q, GS_REG_XYZ2, GS_SET_XYZ((2048 << 4) + x, (2048 << 4) + y, 0)); /* x and y in 1/16 pixels */
}

/* Behind the menus: night blue, and slow ribbons of light. */
#define RIBBONS 4
#define RIBBON_STEPS 48
static qword_t *draw_background(qword_t *q)
{
	static const struct {
		u32 rgb;
		float y, height, speed, length, width;
	} ribbon[RIBBONS] = {
		{0x2848d8, .62f, .10f, .21f, 1.1f, .30f},
		{0x2090f0, .68f, .08f, -.17f, 1.6f, .20f},
		{0x6838d8, .56f, .12f, .13f, .9f, .26f},
		{0x50c8ff, .66f, .09f, .29f, 1.3f, .07f},
	};
	float t = s_frames / (float)video_refresh();
	int i, k, side, w = s_width << 4, h = s_height << 4;

	PACK_GIFTAG(q, GIF_SET_TAG(3 + 2 * 6, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	q = reg(q, GS_REG_TEST_1, GS_SET_TEST(0, 7, 0, 0, 0, 0, 1, 1));
	q = reg(q, GS_REG_ALPHA_1, GS_SET_ALPHA(0, 2, 0, 1, 0)); /* add */
	q = reg(q, GS_REG_PRIM, GS_SET_PRIM(4, 1, 0, 0, 0, 0, 0, 0, 0));
	for (i = 0; i < 3; i++) {
		static const u32 sky[3] = {0x0c1240, 0x0a0e30, 0x04050f};

		q = vertex(q, 0, h * i / 2, sky[i], 128);
		q = vertex(q, w, h * i / 2, sky[i], 128);
	}
	for (i = 0; i < RIBBONS; i++) {
		/* Brightest along a line, and nothing at both edges. */
		for (side = -1; side <= 1; side += 2) {
			PACK_GIFTAG(q, GIF_SET_TAG(1 + 4 * (RIBBON_STEPS + 1), 0, 0, 0, 0, 1), GIF_REG_AD);
			q++;
			q = reg(q, GS_REG_PRIM, GS_SET_PRIM(4, 1, 0, 0, 1, 0, 0, 0, 0));
			for (k = 0; k <= RIBBON_STEPS; k++) {
				float x = k / (float)RIBBON_STEPS, a = 6.2832f * ribbon[i].length * x + t * ribbon[i].speed * 2;
				float y = ribbon[i].y + ribbon[i].height * (sinf(a + i) + .5f * sinf(a * .53f - t * ribbon[i].speed + 2 * i));
				float edge = y + side * ribbon[i].width * (.55f + .45f * sinf(a * .7f + 3 * i)) * (side < 0 ? .25f : 1);
				int bright = 26 + 22 * sinf(a * .8f + 2 * i);

				q = vertex(q, w * x, h * y, ribbon[i].rgb, bright);
				q = vertex(q, w * x, h * edge, ribbon[i].rgb, 0);
			}
		}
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

/* How long the GS takes for what the next screen consists of (`all`), and until it may
   be shown. That hardly changes with the same number of parts to send before, so
   waiting for it a few times is enough. */
static u32 draw_time(const struct rect *to, int show_video, int show_ui, int parts, u32 sent, u32 *all)
{
	static int last[9];
	static struct {
		int left;
		u32 first, all;
	} times[MAX_PARTS + 1], *t;
	int now[9] = {to->x, to->y, to->w, to->h, show_video ? s_w : 0, s_h, show_ui ? s_ui.w : 0, s_mode, 1 + (show_ui ? s_ui.h : 0)}, i;

	if (memcmp(now, last, sizeof(now))) {
		memcpy(last, now, sizeof(now));
		for (i = 0; i <= MAX_PARTS; i++)
			times[i].left = 3;
	}
	t = &times[parts];
	if (t->left) {
		t->left--;
		while (!showable())
			;
		t->first = cpu_ticks() - sent;
		while (!drawn())
			;
		t->all = cpu_ticks() - sent;
	}
	*all = t->all;
	return t->first;
}

void video_present(int show_video, int show_ui, struct video_timing *timing)
{
	static u32 number;
	const void *fresh = NULL;
	u32 wait = cpu_ticks(), sent, draw, ready, period = video_refresh() == 50 ? 20000 * 295 : 16683 * 295;
	int enabled, y, parts = 0, band = s_mode == VIDEO_1080I ? BAND : BAND_SD;
	framebuffer_t *fb = &s_fb[s_back];
	qword_t *q = s_draw->data + 1;
	struct rect to = video_rect();

	show_video = show_video && s_have_video;

	/* The back buffer is still on screen until the last flip has happened. The GS may
	   not even have finished the other one by then. */
	while (s_flip_pending >= 0)
		WaitSema(s_flip_sema);
	wait_drawn();
	number = (number + 1) & 0xffffff;
	number += !number;
	wait = cpu_ticks() - wait;

	q = draw_setup_environment(q, 0, fb, &s_z);
	PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, 0, 1), GIF_REG_AD);
	q++;
	q = reg(q, GS_REG_TEXFLUSH, 0); /* for the new picture */
	if (fb->psm == GS_PSM_16S) {
		PACK_GIFTAG(q, GIF_SET_TAG(2, 0, 0, 0, 0, 1), GIF_REG_AD);
		q++;
		q = reg(q, GS_REG_DIMX, 0x6071243571603524ull); /* -4 to 3; GS_SET_DIMX loses bits */
		q = reg(q, GS_REG_DTHE, 1);
	}
	if (!show_video || to.w < s_width || to.h < s_height)
		q = draw_clear(q, 0, 0, 0, s_width, s_height, 0, 0, 0);
	if (show_ui && s_ui.menu)
		q = draw_background(q);
	for (y = 0; y < s_height; y += band) {
		if (show_video)
			q = draw_video(q, fb, to, y, band);
		if (show_ui)
			q = draw_ui(q, y, band);
		PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, 0, 1), GIF_REG_AD);
		q++;
		q = reg(q, GS_REG_LABEL, GS_SET_LABEL(LABEL(number, y / band + 1), 0xffffffff));
	}
	q = draw_finish(q);
	DMATAG_END(s_draw->data, q - s_draw->data - 1, 0, 0, 0);
	SyncDCache(s_draw->data, q);

	dma_channel_wait(DMA_CHANNEL_GIF, 0);
	if (show_video && s_fresh) {
		fresh = s_fresh;
		parts = video_parts() - (s_partial == fresh ? s_parts : 0);
		s_sent = fresh;
		s_fresh = NULL;
	}
	/* From here on the GS works by itself, and vsync_handler() shows the result. */
	*GS_REG_CSR = 2;
	s_drawing = number;
	s_flip_pending = s_back;
	sent = cpu_ticks();
	if (parts)
		send_parts(video_upload(fresh), video_parts() - parts, video_parts(), s_draw->data);
	else
		send_parts(NULL, 0, 0, s_draw->data);
	ready = draw_time(&to, show_video, show_ui, parts, sent, &draw);
	if (timing) {
		enabled = DIntr();
		timing->done = sent + ready;
		timing->first = ready;
		timing->draw = draw;
		timing->waited = wait;
		timing->vsync = s_vsync_at;
		if (enabled)
			EIntr();
		if ((s32)(timing->vsync - timing->done) > 0)
			timing->vsync -= period;
		else if ((s32)(timing->done - timing->vsync - period) > 0)
			timing->vsync += period;
	}
	s_back ^= 1;
}
