#!/usr/bin/env python3
"""Makes src/font.c from Fira Sans (see vendor/fira). Needs pycairo and the fonts.
Only for changes to the fonts: the result is in the repository.

Every pixel is how much of it is covered, 0 to 7, two to a byte."""
import math
import os

import cairo

LATIN = [chr(c) for c in range(0x20, 0x7f)] + [chr(c) for c in range(0xa1, 0x100)]
BUTTONS = 5  # drawn here: cross, circle, triangle, square


def button(c, n, size):
    """One of the four buttons, as a ring with its symbol."""
    m, r = size / 2, size / 2 - 1
    c.set_line_width(1.5)
    c.arc(m, m, r, 0, 2 * math.pi)
    c.stroke()
    c.set_line_width(2)
    s = size * .19
    if n == 1:
        c.move_to(m - s, m - s), c.line_to(m + s, m + s), c.move_to(m + s, m - s), c.line_to(m - s, m + s)
    elif n == 2:
        c.arc(m, m, size * .22, 0, 2 * math.pi)
    elif n == 3:
        c.move_to(m, m - s * 1.35), c.line_to(m + s * 1.25, m + s * .8), c.line_to(m - s * 1.25, m + s * .8), c.close_path()
    else:
        c.rectangle(m - s, m - s, 2 * s, 2 * s)
    c.stroke()


def render(name, face, pixels, chars, buttons):
    surface = cairo.ImageSurface(cairo.FORMAT_A8, 128, 128)
    c = cairo.Context(surface)
    options = cairo.FontOptions()
    options.set_antialias(cairo.ANTIALIAS_GRAY)
    options.set_hint_style(cairo.HINT_STYLE_SLIGHT)
    c.set_font_options(options)
    c.select_font_face(face)
    c.set_font_size(pixels)
    base = round(pixels * .94)
    data, table = [], []
    for ch in list(range(1, BUTTONS)) * buttons + chars:
        c.set_operator(cairo.OPERATOR_CLEAR)
        c.paint()
        c.set_operator(cairo.OPERATOR_OVER)
        c.save()
        if isinstance(ch, int):
            size = pixels + 1
            c.translate(20, 20 + base - size * .84)
            button(c, ch, size)
            advance, code = size, ch
        else:
            c.move_to(20, 20 + base)
            c.show_text(ch)
            c.new_path()
            advance, code = round(c.text_extents(ch).x_advance), ord(ch)
        c.restore()
        surface.flush()
        stride, raw = surface.get_stride(), bytes(surface.get_data())
        px = [[(raw[y * stride + x] * 7 + 127) // 255 for x in range(128)] for y in range(128)]
        ys = [y for y in range(128) if any(px[y])]
        xs = [x for x in range(128) if any(row[x] for row in px)]
        x0, x1, y0, y1 = (xs[0], xs[-1] + 1, ys[0], ys[-1] + 1) if xs else (20, 20, 20, 20)
        table.append((code, len(data), x1 - x0, y1 - y0, x0 - 20, y0 - 20, advance))
        for y in range(y0, y1):
            row = px[y][x0:x1] + [0] * ((x1 - x0) & 1)
            data += [row[i] | row[i + 1] << 4 for i in range(0, len(row), 2)]
    out = f"static const u8 {name}_pixels[] = {{\n"
    out += "".join("\t" + ",".join(map(str, data[i:i + 32])) + ",\n" for i in range(0, len(data), 32))
    out += f"}};\nstatic const struct glyph {name}_glyphs[] = {{\n"
    out += "".join("\t{%d, %d, %d, %d, %d, %d, %d},\n" % g for g in table)
    out += f"}};\nconst struct font {name} = {{{name}_pixels, {name}_glyphs, {len(table)}, {base}}};\n"
    return out, len(data)


here = os.path.dirname(os.path.abspath(__file__))
text = "/* Made by tools/make_font.py from Fira Sans, under the SIL Open Font License; see\n   vendor/fira/LICENSE. */\n#include \"font.h\"\n\n"
for args in (("font_body", "Fira Sans Medium", 19, LATIN, 1), ("font_title", "Fira Sans SemiBold", 29, LATIN, 0),
             ("font_big", "Fira Sans SemiBold", 62, list(" 0123456789"), 0)):
    part, size = render(*args)
    text += part + "\n"
    print(args[0], size, "bytes")
with open(os.path.join(here, "..", "src", "font.c"), "w") as f:
    f.write(text)
