#include "ui.h"

#include <kernel.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pad.h"
#include "version.h"
#include "video.h"

#define ROW 28     /* height of a line in a menu */
#define LINE 25    /* and in a text */
#define PADDING 16 /* inside a panel */
#define RADIUS 12

int ui_left, ui_right, ui_top, ui_bottom;

static u8 s_screen[UI_MAX_W * UI_MAX_H] __attribute__((aligned(64)));
static u8 s_box[UI_BOX_W * UI_BOX_H] __attribute__((aligned(64)));
static u8 *s_canvas = s_screen;
static int s_w, s_h; /* of the canvas */
static char s_status[40];
static enum color s_status_color;

/* ---- shapes ---- */

/* A rectangle with round corners. With `ground` it becomes what later text stands on, and
   `color` has to be the same colour; or else `ground` is -1, and `cover` is how strong it is. */
static void shape(int x, int y, int w, int h, float radius, int ground, enum color color, int cover)
{
	int i, j, r = ceilf(radius);

	for (j = y < 0 ? -y : 0; j < h && y + j < s_h; j++) {
		u8 *row = &s_canvas[(y + j) * s_w + x];
		float dy = j < r ? radius - j - .5f : j >= h - r ? j + .5f - (h - radius) : 0;

		for (i = x < 0 ? -x : 0; i < w && x + i < s_w; i++) {
			float dx = i < r ? radius - i - .5f : i >= w - r ? i + .5f - (w - radius) : 0, inside = 1;

			if (ground >= 0 && dy <= 0 && i == r) { /* nothing but the same until the other side */
				int n = w - r < s_w - x ? w - 2 * r : s_w - x - r;

				if (n > 0) {
					memset(row + i, UI_PIXEL(ground, 0, 0), n);
					i += n - 1;
					continue;
				}
			}
			if (dx > 0 && dy > 0) {
				inside = radius + .5f - sqrtf(dx * dx + dy * dy);
				if (inside <= 0)
					continue;
			}
			if (inside >= 1)
				row[i] = ground < 0 ? UI_PIXEL(row[i] >> 6, color, cover) : (u32)UI_PIXEL(ground, 0, 0);
			else
				row[i] = UI_PIXEL(row[i] >> 6, color, (int)(inside * cover + .5f));
		}
	}
}

static void dot(int x, int y, float radius, enum color color, int cover)
{
	int r = ceilf(radius);

	shape(x - r, y - r, 2 * r, 2 * r, radius, -1, color, cover);
}

/* A small arrow; `dx`, `dy` is where it points. */
static void arrow(int x, int y, int dx, int dy, enum color color)
{
	int i, k;

	for (i = 0; i < 6; i++)
		for (k = -i; k <= i; k++) {
			int px = x + (dx ? dx * (3 - i) : k), py = y + (dy ? dy * (3 - i) : k);
			u8 *p = &s_canvas[py * s_w + px];

			if (px >= 0 && px < s_w && py >= 0 && py < s_h)
				*p = UI_PIXEL(*p >> 6, color, k == -i || k == i ? 4 : 7);
		}
}

void ui_panel(int x, int y, int w, int h)
{
	shape(x, y, w, h, RADIUS, ON_PANEL, COL_PANEL, 7);
}

void ui_bar(int x, int y, int w, int h, int value, int max)
{
	int n = w * value / max;

	shape(x, y, w, h, h / 2.f, -1, COL_DIM, 2);
	if (n)
		shape(x, y, n < h ? h : n, h, h / 2.f, -1, COL_TITLE, 7);
}

void ui_stick(int x, int y, int radius, int vx, int vy)
{
	int reach = radius - 10;

	dot(x, y, radius, COL_DIM, 2);
	dot(x + (vx - 128) * reach / 128, y + (vy - 128) * reach / 128, 9, COL_TITLE, 7);
}

/* ---- text ---- */

static const struct glyph *find(const struct font *f, int code)
{
	static const struct font *last;
	static u8 place[128]; /* of the usual ones in `last`, plus one */
	int low = 0, high = f->n - 1;

	if (f != last) {
		memset(place, 0, sizeof(place));
		for (; low < f->n && f->glyphs[low].code < 128; low++)
			place[f->glyphs[low].code] = low + 1;
		last = f;
		low = 0;
	}
	if (code < 128 && place[code])
		return &f->glyphs[place[code] - 1];
	while (low <= high) {
		int middle = (low + high) / 2;

		if (f->glyphs[middle].code == code)
			return &f->glyphs[middle];
		if (f->glyphs[middle].code < code)
			low = middle + 1;
		else
			high = middle - 1;
	}
	return code == '?' ? NULL : find(f, '?');
}

/* The next character of a UTF-8 text. What is none counts as Latin-1. */
static int next(const char **s)
{
	const u8 *p = (const u8 *)*s;
	int n = p[0] >= 0xf0 ? 3 : p[0] >= 0xe0 ? 2 : p[0] >= 0xc2 ? 1 : 0, code = n ? p[0] & (0x3f >> n) : p[0], i;

	for (i = 1; i <= n; i++) {
		if ((p[i] & 0xc0) != 0x80) {
			*s += 1;
			return p[0];
		}
		code = code << 6 | (p[i] & 0x3f);
	}
	*s += n + 1;
	return code;
}

int ui_width(const struct font *f, const char *text)
{
	int w = 0;

	while (*text) {
		const struct glyph *g = find(f, next(&text));
		w += g ? g->advance : 0;
	}
	return w;
}

int ui_font_text(const struct font *f, int x, int y, enum color color, const char *text)
{
	static const u8 button[5] = {0, COL_TITLE, COL_BAD, COL_GOOD, COL_PINK};
	int i, j;

	while (*text) {
		const struct glyph *g = find(f, next(&text));
		const u8 *in;
		int c;

		if (!g)
			continue;
		c = (g->code < 5 ? button[g->code] : color) << 3;
		in = f->pixels + g->at;
		for (j = 0; j < g->h; j++, in += (g->w + 1) / 2) {
			int px = x + g->x, py = y + g->y + j;
			u8 *out = &s_canvas[py * s_w + px];

			if (py < 0 || py >= s_h || px < 0 || px + g->w > s_w)
				continue;
			for (i = 0; i < g->w; i += 2) {
				int two = in[i / 2]; /* pixels; most are empty */

				if (two & 15)
					out[i] = (out[i] & 0xc0) | c | (two & 15);
				if (two >> 4)
					out[i + 1] = (out[i + 1] & 0xc0) | c | two >> 4;
			}
		}
		x += g->advance;
	}
	return x;
}

int ui_text(int x, int y, enum color color, const char *fmt, ...)
{
	char buf[160];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	return ui_font_text(&font_body, x, y, color, buf);
}

static void text_right(int x, int y, enum color color, const char *text)
{
	ui_font_text(&font_body, x - ui_width(&font_body, text), y, color, text);
}

int ui_wrapped(int x, int y, int width, enum color color, const char *s)
{
	char line[120];

	while (*s) {
		int n = 0, cut = 0;

		/* as many words as fit */
		while (s[n] && s[n] != '\n' && n < (int)sizeof(line) - 1) {
			line[n] = s[n];
			line[++n] = 0;
			if (s[n] && s[n] != ' ' && s[n] != '\n')
				continue;
			if (cut && ui_width(&font_body, line) > width)
				break;
			cut = n;
		}
		if (!cut)
			cut = n;
		line[cut] = 0;
		ui_font_text(&font_body, x, y, color, line);
		y += LINE;
		s += cut;
		if (*s == ' ' || *s == '\n')
			s++;
	}
	return y;
}

/* ---- screens ---- */

void ui_status(const char *text, enum color color)
{
	snprintf(s_status, sizeof(s_status), "%s", text);
	s_status_color = color;
}

void ui_begin(const char *title)
{
	int margin = video_ui_h * 7 / 100, width = video_ui_w - 80 < 760 ? video_ui_w - 80 : 760, x;

	s_canvas = s_screen;
	s_w = video_ui_w;
	s_h = video_ui_h;
	memset(s_screen, 0, s_w * s_h);
	ui_left = (s_w - width) / 2;
	ui_right = ui_left + width;
	ui_top = margin + 50;
	ui_bottom = s_h - margin - 34;
	if (title) {
		ui_font_text(&font_title, ui_left + 4, margin, COL_TEXT, title);
	} else {
		x = ui_font_text(&font_title, ui_left + 4, margin, COL_TITLE, "PS2");
		ui_font_text(&font_title, x + 7, margin, COL_TEXT, "EmotionStream");
	}
	if (s_status[0]) {
		text_right(ui_right - 4, margin + 9, COL_DIM, s_status);
		dot(ui_right - 16 - ui_width(&font_body, s_status), margin + 21, 5, s_status_color, 7);
	}
}

void ui_end(const char *hint)
{
	if (hint)
		ui_text(ui_left + 4, ui_bottom + 11, COL_DIM, "%s", hint);
	text_right(ui_right - 4, ui_bottom + 11, COL_DIM, "v" PM_APP_VERSION);
	video_set_menu(s_screen);
	video_present(0, 1, NULL);
}

/* A panel in the middle; returns its top. */
static int middle(int height)
{
	int y = ui_top + (ui_bottom - ui_top - height) * 2 / 5;

	ui_panel(ui_left, y, ui_right - ui_left, height);
	return y;
}

int ui_busy(void *text)
{
	static int tick;
	int i, x, y;

	ui_begin(NULL);
	y = middle(150);
	x = (ui_left + ui_right) / 2;
	for (i = 0; i < 8; i++) {
		int age = (tick / 5 - i) & 7;

		dot(x + lrintf(20 * sinf(i * .7854f)), y + 52 - lrintf(20 * cosf(i * .7854f)), 4, COL_TITLE, age < 6 ? 7 - age : 1);
	}
	ui_text(x - ui_width(&font_body, text) / 2, y + 97, COL_TEXT, "%s", (const char *)text);
	ui_end(CIRCLE " Cancel");
	tick++;
	return pad_pressed() & PAD_CIRCLE;
}

/* Writes it where nothing can be seen. */
static int text_height(const char *text, int width)
{
	int h, before = s_h;

	s_h = 0;
	h = ui_wrapped(0, 0, width, COL_TEXT, text);
	s_h = before;
	return h;
}

static void text_panel(const char *text, int more)
{
	int width = ui_right - ui_left - 2 * PADDING - 8, h = text_height(text, width);
	int y = middle(h + more + 2 * PADDING);

	ui_wrapped(ui_left + PADDING + 4, y + PADDING, width, COL_TEXT, text);
}

void ui_message(const char *title, const char *text)
{
	pad_pressed();
	do {
		ui_begin(title);
		text_panel(text, 0);
		ui_end(CROSS " OK");
		WaitSema(video_vsync_sema);
	} while (!(pad_pressed() & (PAD_CROSS | PAD_CIRCLE)));
}

int ui_confirm(const char *title, const char *text, int seconds)
{
	int t, all = seconds * video_refresh();
	u32 b;

	pad_pressed();
	for (t = all; t > 0; t--) {
		ui_begin(title);
		text_panel(text, 0);
		ui_bar(ui_left + 4, ui_bottom - 14, ui_right - ui_left - 8, 8, t, all);
		ui_end(CROSS " Yes    " CIRCLE " No");
		WaitSema(video_vsync_sema);
		b = pad_pressed();
		if (b & PAD_CROSS)
			return 1;
		if (b & PAD_CIRCLE)
			return 0;
	}
	return 0;
}

/* Where item `i` is, from the first one that can be seen. */
static int item_y(const struct ui_item *items, int first, int i)
{
	int y = 0, k;

	for (k = first; k < i; k++)
		y += ROW + (items[k + 1].gap ? 12 : 0);
	return y;
}

int ui_menu(const char *title, const struct ui_item *items, int n, int *sel, const char *hint, int frames)
{
	int i, first = 0, t, width, y, height;
	float bar = -1; /* where the selection is drawn; it slides */
	u32 b;

	for (t = 0; !frames || t < frames; t++) {
		if (*sel >= n)
			*sel = n - 1;
		if (*sel < 0)
			*sel = 0;
		ui_begin(title);
		width = ui_right - ui_left;
		height = ui_bottom - ui_top - PADDING;
		if (first > *sel)
			first = *sel;
		while (item_y(items, first, *sel) + ROW > height)
			first++;
		for (i = first; i < n && item_y(items, first, i) + ROW <= height; i++)
			;
		ui_panel(ui_left, ui_top, width, item_y(items, first, i - 1) + ROW + PADDING);
		if (first) /* there is more */
			arrow((ui_left + ui_right) / 2, ui_top + 4, 0, -1, COL_TITLE);
		if (i < n)
			arrow((ui_left + ui_right) / 2, ui_top + item_y(items, first, i - 1) + ROW + 12, 0, 1, COL_TITLE);

		y = item_y(items, first, *sel);
		bar = bar < 0 || fabsf(y - bar) < 1 ? y : bar + (y - bar) * .4f;
		shape(ui_left + 8, ui_top + 8 + (int)bar, width - 16, ROW, 8, ON_SELECT, COL_SELECT, 7);
		for (i--; i >= first; i--) {
			int at = ui_top + 8 + item_y(items, first, i) + 2, right = ui_right - 20;

			ui_text(ui_left + 20, at, COL_TEXT, "%s", items[i].label);
			if (!items[i].value[0])
				continue;
			if (items[i].adjust && i == *sel) {
				arrow(right - 3, at + 12, 1, 0, COL_TEXT);
				right -= 16;
				arrow(right - ui_width(&font_body, items[i].value) - 12, at + 12, -1, 0, COL_TEXT);
			}
			text_right(right, at, i == *sel ? COL_TEXT : items[i].adjust ? COL_TITLE : COL_DIM, items[i].value);
		}
		ui_end(hint);
		WaitSema(video_vsync_sema);

		b = pad_pressed();
		if (b & PAD_UP)
			*sel = (*sel + n - 1) % n;
		if (b & PAD_DOWN)
			*sel = (*sel + 1) % n;
		if (b & PAD_CROSS)
			return *sel;
		if (b & PAD_CIRCLE)
			return UI_BACK;
		if (b & PAD_TRIANGLE)
			return UI_EXTRA;
		if (b & PAD_LEFT)
			return UI_LEFT;
		if (b & PAD_RIGHT)
			return UI_RIGHT;
	}
	return UI_TIMEOUT;
}

int ui_edit_ip(const char *title, u32 *ip)
{
	const int cell = 24, between = 16;
	int pos = 0, step, i;
	u8 v[4];
	u32 b;

	memcpy(v, ip, 4);
	for (;;) {
		static const u8 place[3] = {100, 10, 1};
		int octet = pos / 3, value = v[octet], x, y;

		ui_begin(title);
		y = middle(130) + 46;
		x = (ui_left + ui_right - 12 * cell - 3 * between) / 2;
		for (i = 0; i < 12; i++) {
			char digit[2] = {'0' + v[i / 3] / place[i % 3] % 10, 0};

			if (i == pos) {
				shape(x, y - 3, cell, 42, 7, ON_SELECT, COL_SELECT, 7);
				arrow(x + cell / 2, y - 16, 0, -1, COL_TITLE);
				arrow(x + cell / 2, y + 52, 0, 1, COL_TITLE);
			}
			ui_font_text(&font_title, x + (cell - ui_width(&font_title, digit)) / 2, y, COL_TEXT, digit);
			x += cell;
			if (i % 3 == 2 && i < 11) {
				ui_font_text(&font_title, x + 4, y, COL_DIM, ".");
				x += between;
			}
		}
		ui_end(CROSS " Save    " CIRCLE " Cancel    D-pad: change");
		WaitSema(video_vsync_sema);

		b = pad_pressed();
		step = !!(b & PAD_UP) - !!(b & PAD_DOWN);
		value += step * place[pos % 3];
		if (value >= 0 && value <= 255)
			v[octet] = value;
		if (b & PAD_LEFT && pos)
			pos--;
		if (b & PAD_RIGHT && pos < 11)
			pos++;
		if (b & PAD_CIRCLE)
			return 0;
		if (b & PAD_CROSS) {
			memcpy(ip, v, 4);
			return 1;
		}
	}
}

void ui_overlay(const struct ui_overlay *o)
{
	int i, w = 0, n;

	for (i = 0; i < o->n; i++) {
		n = ui_width(&font_body, o->line[i]);
		w = n > w ? n : w;
	}
	w = (w + 2 * PADDING + 15) & ~15;
	s_canvas = s_box;
	s_w = w < UI_BOX_W ? w : UI_BOX_W;
	s_h = o->n ? o->n * LINE + 20 : 0;
	if (o->n) {
		memset(s_box, 0, s_w * s_h);
		ui_panel(0, 0, s_w, s_h);
		for (i = 0; i < o->n; i++)
			ui_font_text(&font_body, PADDING, 9 + i * LINE, o->color[i], o->line[i]);
	}
	video_set_box(s_box, s_w, s_h);
	s_canvas = s_screen;
}
