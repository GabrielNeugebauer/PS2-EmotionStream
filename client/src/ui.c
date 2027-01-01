#include "ui.h"

#include <kernel.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pad.h"
#include "video.h"

extern const u8 msx[]; /* 8x8 font from libdebug */

#define WIDTH (UI_COLS * 8)
#define HEIGHT 196
#define LEFT ((video_ui_w - WIDTH) / 2)
#define TOP ((video_ui_h - HEIGHT) / 2)

static u8 s_canvas[UI_MAX_W * UI_MAX_H] __attribute__((aligned(64)));

static void rect(int x, int y, int w, int h, u8 color)
{
	int j;

	for (j = y; j < y + h; j++)
		memset(&s_canvas[j * UI_MAX_W + x], color, w);
}

static void draw(int x, int y, u8 color, const char *s)
{
	int i, j;

	for (; *s && x + 8 <= video_ui_w; s++, x += 8)
		for (j = 0; j < 8; j++)
			for (i = 0; i < 8; i++)
				if (msx[(u8)*s * 8 + j] & (0x80 >> i))
					s_canvas[(y + j) * UI_MAX_W + x + i] = color;
}

void ui_begin(const char *title)
{
	rect(0, 0, video_ui_w, video_ui_h, COL_BACK);
	draw(LEFT, TOP, COL_TITLE, title);
	rect(LEFT, TOP + 12, WIDTH, 1, COL_TITLE);
}

void ui_text(int col, int row, u8 color, const char *fmt, ...)
{
	char buf[UI_COLS + 1];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	draw(LEFT + col * 8, TOP + 20 + row * 12, color, buf);
}

void ui_bar(int col, int row, int width, int value, int max)
{
	int x = LEFT + col * 8, y = TOP + 20 + row * 12, w = width * 8;

	rect(x, y, w, 8, COL_BAR);
	rect(x, y, w * value / max, 8, COL_TITLE);
}

static void show(void)
{
	video_set_ui(s_canvas);
	video_present(0, 1, NULL);
}

void ui_end(const char *hint)
{
	if (hint)
		draw(LEFT, TOP + HEIGHT - 8, COL_DIM, hint);
	show();
}

int ui_busy(void *text)
{
	static int tick;

	ui_begin("PS2-EmotionStream");
	ui_text(0, 5, COL_TEXT, "%s%.*s", (const char *)text, 1 + tick / 8 % 3, "...");
	ui_end("O Cancel");
	tick++;
	return pad_pressed() & PAD_CIRCLE;
}

/* Draw text wrapped to the screen width. */
static void wrapped(int row, const char *s)
{
	while (*s) {
		int n = strlen(s), cut = n;
		const char *nl = strchr(s, '\n');

		if (nl && nl - s <= UI_COLS) {
			cut = n = nl - s;
		} else if (n > UI_COLS) {
			for (cut = UI_COLS; cut > 0 && s[cut] != ' '; cut--)
				;
			if (!cut)
				cut = UI_COLS;
		}
		ui_text(0, row++, COL_TEXT, "%.*s", cut, s);
		s += cut;
		if (*s == ' ' || *s == '\n')
			s++;
	}
}

void ui_message(const char *title, const char *text)
{
	pad_pressed();
	do {
		ui_begin(title);
		wrapped(2, text);
		ui_end("X OK");
		WaitSema(video_vsync_sema);
	} while (!(pad_pressed() & (PAD_CROSS | PAD_CIRCLE)));
}

int ui_confirm(const char *title, const char *text, int seconds)
{
	u32 b;
	int t;

	pad_pressed();
	for (t = seconds * video_refresh(); t > 0; t--) {
		ui_begin(title);
		wrapped(2, text);
		ui_text(0, 10, COL_TITLE, "%d", t / video_refresh() + 1);
		ui_end("X Yes   O No");
		WaitSema(video_vsync_sema);
		b = pad_pressed();
		if (b & PAD_CROSS)
			return 1;
		if (b & PAD_CIRCLE)
			return 0;
	}
	return 0;
}

int ui_menu(const char *title, const struct ui_item *items, int n, int *sel, const char *hint, int frames)
{
	const int rows = 12;
	int i, first, t;
	u32 b;

	for (t = 0; !frames || t < frames; t++) {
		if (*sel >= n)
			*sel = n - 1;
		if (*sel < 0)
			*sel = 0;
		first = *sel < rows ? 0 : *sel - rows + 1;
		ui_begin(title);
		for (i = first; i < n && i < first + rows; i++) {
			int row = i - first;
			if (i == *sel)
				rect(LEFT - 4, TOP + 18 + row * 12, WIDTH + 8, 12, COL_BAR);
			ui_text(0, row, COL_TEXT, "%s", items[i].label);
			if (items[i].value[0])
				ui_text(UI_COLS - strlen(items[i].value), row, i == *sel ? COL_TITLE : COL_DIM, "%s", items[i].value);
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
	u8 v[4];
	int pos = 0, step;
	u32 b;

	memcpy(v, ip, 4);
	for (;;) {
		static const u8 place[3] = {100, 10, 1};
		int octet = pos / 3, value = v[octet];

		ui_begin(title);
		ui_text(4, 4, COL_TEXT, "%03d.%03d.%03d.%03d", v[0], v[1], v[2], v[3]);
		ui_text(4 + pos + octet, 5, COL_TITLE, "^");
		ui_text(0, 8, COL_DIM, "Up/Down change, Left/Right move");
		ui_end("X Save  O Cancel");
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
	const int left = 16, top = 14; /* in the corner, whatever the size of the canvas */
	int i;

	memset(s_canvas, COL_NONE, sizeof(s_canvas));
	if (o->n) {
		rect(left - 4, top - 4, WIDTH + 8, 6 + 10 * o->n, COL_GLASS);
		for (i = 0; i < o->n; i++)
			draw(left, top + 10 * i, o->color[i] ? o->color[i] : COL_TEXT, o->line[i]);
	}
	video_set_ui(s_canvas);
}
