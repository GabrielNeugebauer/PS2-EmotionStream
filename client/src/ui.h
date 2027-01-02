/* Menus and messages. Main thread only. */
#ifndef PM_UI_H
#define PM_UI_H

#include <tamtypes.h>

#include "font.h"
#include "video.h" /* for the colours */

/* ---- drawing a screen ---- */

/* Where there is room between the title and the hint, in pixels. Set by ui_begin(). */
extern int ui_left, ui_right, ui_top, ui_bottom;

void ui_begin(const char *title); /* NULL for the name of the program */
void ui_status(const char *text, enum color color); /* in the top right corner of all screens from now on */
void ui_panel(int x, int y, int w, int h);
/* Text in UTF-8, with its top left corner at x, y. Returns where it ends. */
int ui_text(int x, int y, enum color color, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
int ui_font_text(const struct font *f, int x, int y, enum color color, const char *text);
int ui_width(const struct font *f, const char *text);
int ui_wrapped(int x, int y, int width, enum color color, const char *text); /* returns the next line */
void ui_bar(int x, int y, int w, int h, int value, int max);
void ui_stick(int x, int y, int radius, int vx, int vy); /* 0 to 255 */
void ui_end(const char *hint); /* draws the hint at the bottom and shows the screen */

/* ---- whole screens ---- */

struct ui_item {
	char label[40];
	char value[28]; /* drawn on the right */
	u8 adjust;      /* left and right change the value */
	u8 gap;         /* some space above */
};

/* Shows that something is going on; returns 1 when Circle is pressed.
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

/* A small box over the video with up to UI_OVERLAY lines; 0 lines clear it. */
#define UI_OVERLAY 6
struct ui_overlay {
	char line[UI_OVERLAY][56];
	u8 color[UI_OVERLAY]; /* enum color */
	int n;
};
void ui_overlay(const struct ui_overlay *o);

#endif
