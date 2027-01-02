/* The fonts of the user interface, see tools/make_font.py. */
#ifndef PM_FONT_H
#define PM_FONT_H

#include <tamtypes.h>

struct glyph {
	u16 code;
	u16 at; /* first byte; each row begins with a new one */
	u8 w, h;
	s8 x, y; /* from the left and the top of the line */
	u8 advance;
};

struct font {
	const u8 *pixels;
	const struct glyph *glyphs; /* sorted by code */
	int n, base;                /* line on which the letters stand */
};

extern const struct font font_body, font_title, font_big; /* the last one only has digits */

/* The buttons, in font_body. */
#define CROSS "\1"
#define CIRCLE "\2"
#define TRIANGLE "\3"
#define SQUARE "\4"

#endif
