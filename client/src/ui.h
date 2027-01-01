/* Text menus. Main thread only. */
#ifndef PM_UI_H
#define PM_UI_H

#include <tamtypes.h>

#include "video.h" /* for the colours */

#define UI_COLS 36 /* centred on the screen */

struct ui_item {
	char label[40];
	char value[28]; /* drawn on the right; items with a value react to left/right */
};

void ui_begin(const char *title);
void ui_text(int col, int row, u8 color, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void ui_end(const char *hint); /* draws the footer and shows the screen */

/* Shows a message with an animated ellipsis; returns 1 when Circle is pressed.
   Fits session.h's wait_fn, with `text` as the argument. */
int ui_busy(void *text);
int ui_confirm(const char *title, const char *text, int seconds); /* 1 if Cross is pressed in time */
void ui_message(const char *title, const char *text); /* waits for Cross */

enum { UI_BACK = -1, UI_LEFT = -2, UI_RIGHT = -3, UI_TIMEOUT = -4, UI_EXTRA = -5 };

/* Runs a menu until something is chosen. Returns the item index, or one of the
   codes above with *sel on the item concerned. `frames` limits how long it
   runs, 0 for no limit. */
int ui_menu(const char *title, const struct ui_item *items, int n, int *sel, const char *hint, int frames);

/* Edit an IPv4 address in network byte order. Returns 0 if cancelled. */
int ui_edit_ip(const char *title, u32 *ip);

/* A horizontal gauge, `width` characters long. */
void ui_bar(int col, int row, int width, int value, int max);

/* A small box over the video with up to UI_OVERLAY lines; 0 lines clear it. */
#define UI_OVERLAY 6
struct ui_overlay {
	char line[UI_OVERLAY][UI_COLS + 1];
	u8 color[UI_OVERLAY]; /* 0 means COL_TEXT */
	int n;
};
void ui_overlay(const struct ui_overlay *o);

#endif
