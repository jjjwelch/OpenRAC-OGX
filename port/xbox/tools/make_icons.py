#!/usr/bin/env python3
"""Draw the port's own Xbox buttons, controller and hard disk and write them as a C++ table.

    python3 port/xbox/tools/make_icons.py [--preview out.png]

Output: port/xbox/gfx/icons_data.inc, which gfx/icons.cpp puts over the game's PlayStation button
cells (row 96 of its fonts, 24 x 16 a cell) and its memory card icon (64 x 64; the arrow that turns
over it stays the game's), the controller of its Controls page and that page's preview, and the
memory cards of the Save and Load previews. Everything here is drawn by this script: no picture of the game's or Microsoft's
is read. Needs cairocffi and Pillow.
"""
import argparse
import math
from pathlib import Path

import cairocffi as cairo

# The Controls page's ground, as the game's picture has it (8, 8, 16).
GROUND = (8 / 255, 8 / 255, 16 / 255)

OUT = Path(__file__).resolve().parents[1] / "gfx/icons_data.inc"


def surface(w, h):
    s = cairo.ImageSurface(cairo.FORMAT_ARGB32, w, h)
    return s, cairo.Context(s)


def glyph(c, text, cx, cy, size, colour, bold=True):
    c.select_font_face("DejaVu Sans", cairo.FONT_SLANT_NORMAL,
                       cairo.FONT_WEIGHT_BOLD if bold else cairo.FONT_WEIGHT_NORMAL)
    c.set_font_size(size)
    x, y, w, h, _, _ = c.text_extents(text)
    c.move_to(cx - x - w / 2, cy - y - h / 2)
    c.set_source_rgba(*colour)
    c.show_text(text)


def round_button(text, dark, mid, light, letter):
    """A coloured domed button, 16 pixels wide, at the place the game's round ones have."""
    s, c = surface(24, 16)
    cx, cy, r = 9.5, 8.0, 7.6
    c.arc(cx, cy, r, 0, 2 * math.pi)
    c.set_source_rgba(0.06, 0.06, 0.06, 1)
    c.fill()
    g = cairo.RadialGradient(cx, cy - 2.5, 0.5, cx, cy, r)
    g.add_color_stop_rgb(0, *light)
    g.add_color_stop_rgb(0.55, *mid)
    g.add_color_stop_rgb(1, *dark)
    c.arc(cx, cy, r - 0.7, 0, 2 * math.pi)
    c.set_source(g)
    c.fill()
    if text:
        glyph(c, text, cx, cy, 11.5, letter)
    return s


def small_button(fill, rim):
    """The black and the white button: a plain small disc."""
    s, c = surface(24, 16)
    cx, cy = 13.5, 8.0
    c.arc(cx, cy, 6.6, 0, 2 * math.pi)
    c.set_source_rgb(*rim)
    c.fill()
    g = cairo.RadialGradient(cx, cy - 2.2, 0.4, cx, cy, 6)
    g.add_color_stop_rgb(0, *[min(1, v + 0.28) for v in fill])
    g.add_color_stop_rgb(1, *fill)
    c.arc(cx, cy, 5.4, 0, 2 * math.pi)
    c.set_source(g)
    c.fill()
    return s


def trigger(text):
    """A trigger: a grey tab with its outer top corner rounded off, and its letter."""
    s, c = surface(24, 16)
    x0, x1, y0, y1 = 4.0, 23.5, 1.5, 14.5
    if text == "R":
        c.translate(27.5, 0)
        c.scale(-1, 1)

    def shape(i):
        c.new_path()
        c.move_to(x0 + i, y1 - i)
        c.line_to(x0 + i, y0 + 7)
        c.curve_to(x0 + i, y0 + 2 + i, x0 + 4, y0 + i, x0 + 8, y0 + i)
        c.line_to(x1 - i, y0 + i)
        c.line_to(x1 - i, y1 - i)
        c.close_path()

    shape(0)
    c.set_source_rgb(0.55, 0.55, 0.55)
    c.fill()
    g = cairo.LinearGradient(0, y0, 0, y1)
    g.add_color_stop_rgb(0, 0.30, 0.30, 0.31)
    g.add_color_stop_rgb(1, 0.12, 0.12, 0.13)
    shape(1.0)
    c.set_source(g)
    c.fill()
    c.identity_matrix()
    glyph(c, text, 13.8, 8.2, 11.5, (0.95, 0.95, 0.95, 1))
    return s


def rounded(c, x, y, w, h, r):
    c.new_path()
    c.arc(x + w - r, y + r, r, -math.pi / 2, 0)
    c.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
    c.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
    c.arc(x + r, y + r, r, math.pi, 1.5 * math.pi)
    c.close_path()


def hard_disk():
    """An open hard disk: a dark case, its platter, the arm and a green light."""
    s, c = surface(64, 64)
    draw_disk(c)
    return s


def draw_disk(c):
    rounded(c, 5, 1, 54, 62, 5)
    g = cairo.LinearGradient(5, 1, 59, 63)
    g.add_color_stop_rgb(0, 0.42, 0.44, 0.48)
    g.add_color_stop_rgb(1, 0.14, 0.15, 0.17)
    c.set_source(g)
    c.fill()
    rounded(c, 7, 3, 50, 58, 4)
    c.set_source_rgb(0.16, 0.17, 0.20)
    c.fill()
    for x, y in ((10.5, 6.5), (53.5, 6.5), (10.5, 57.5), (53.5, 57.5)):
        c.arc(x, y, 1.7, 0, 7)
        c.set_source_rgb(0.62, 0.64, 0.68)
        c.fill()
    # The platter, brighter in two bands; dark enough for the game's pale arrow to show.
    px, py, pr = 32, 27, 22
    c.arc(px, py, pr + 0.8, 0, 7)
    c.set_source_rgb(0.08, 0.08, 0.10)
    c.fill()
    g = cairo.LinearGradient(px - pr, py - pr, px + pr, py + pr)
    for at, v in ((0, 0.30), (0.3, 0.52), (0.5, 0.34), (0.72, 0.54), (1, 0.27)):
        g.add_color_stop_rgb(at, v, v, min(1, v + 0.03))
    c.arc(px, py, pr, 0, 7)
    c.set_source(g)
    c.fill()
    for r, v in ((6.5, 0.16), (4.6, 0.60), (1.6, 0.15)):
        c.arc(px, py, r, 0, 7)
        c.set_source_rgb(v, v, v + 0.03)
        c.fill()
    # The arm, from its pivot at the lower right to the platter.
    c.set_line_cap(cairo.LINE_CAP_ROUND)
    for w, v in ((6.0, 0.10), (4.0, 0.50)):
        c.move_to(48, 51)
        c.line_to(38, 36)
        c.set_line_width(w)
        c.set_source_rgb(v, v, v + 0.02)
        c.stroke()
    c.arc(48, 51, 5.4, 0, 7)
    c.set_source_rgb(0.10, 0.10, 0.12)
    c.fill()
    c.arc(48, 51, 4.2, 0, 7)
    c.set_source_rgb(0.70, 0.71, 0.74)
    c.fill()
    # The light.
    rounded(c, 12, 53, 14, 4.5, 1.6)
    c.set_source_rgb(0.35, 0.85, 0.12)
    c.fill()


# The game's text prints the button cells at about 1.45 times their colour (the grey of its text
# colour over 0x80), so the cells are written that much darker.
TEXT_LIGHT = 0.69
Y_CELL = 2  # written as drawn (main)


def texels(s, light=1.0):
    """The surface's pixels as 0xAABBGGRR, not premultiplied, alpha 255 opaque."""
    s.flush()
    w, h, stride, data = s.get_width(), s.get_height(), s.get_stride(), bytes(s.get_data())
    out = []
    for y in range(h):
        for x in range(w):
            b, g, r, a = data[y * stride + 4 * x: y * stride + 4 * x + 4]
            if a:
                r, g, b = (min(255, int(v * 255 / a * light + 0.5)) for v in (r, g, b))
            out.append(a << 24 | b << 16 | g << 8 | r)
    return out


def outlined(c, fill, width=1.6, line=(0.10, 0.10, 0.11)):
    c.set_source_rgb(*fill)
    c.fill_preserve()
    c.set_source_rgb(*line)
    c.set_line_width(width)
    c.stroke()


FACE = {  # letter: dark, middle, light
    "A": ((0.10, 0.34, 0.04), (0.24, 0.60, 0.10), (0.50, 0.82, 0.28)),
    "X": ((0.05, 0.14, 0.45), (0.12, 0.30, 0.74), (0.38, 0.58, 0.95)),
    "Y": ((0.50, 0.34, 0.00), (0.80, 0.60, 0.04), (0.98, 0.84, 0.30)),
    "B": ((0.42, 0.03, 0.03), (0.72, 0.10, 0.08), (0.94, 0.38, 0.32)),
}


def face_button(c, letter, x, y, r):
    dark, mid, light = FACE[letter]
    c.new_path()
    c.arc(x, y, r + 1, 0, 7)
    c.set_source_rgb(0.08, 0.08, 0.09)
    c.fill()
    g = cairo.RadialGradient(x, y - r * 0.35, r * 0.05, x, y, r)
    g.add_color_stop_rgb(0, *light)
    g.add_color_stop_rgb(0.55, *mid)
    g.add_color_stop_rgb(1, *dark)
    c.arc(x, y, r, 0, 7)
    c.set_source(g)
    c.fill()
    glyph(c, letter, x, y, r * 1.45, (1, 1, 1, 1))


def stick(c, x, y, r):
    c.new_path()
    c.arc(x, y, r, 0, 7)
    outlined(c, (0.30, 0.30, 0.31))
    c.arc(x, y, r * 0.72, 0, 7)
    outlined(c, (0.19, 0.19, 0.20), 1)


BODY = (0.43, 0.43, 0.44)
# The callouts' colour on the Controls page.
CALLOUT = (0.62, 0.42, 0.13)
PAD_W, PAD_H = 224, 132
# The gap between the shoulders (from x, to x, down to y), where the page's labels hang: nothing is
# drawn or cleared there. No wider than the labels of the five languages' pages: the PlayStation
# pad's own shoulders reach in as far as 72 and, below row 13, back from 152.
GAP = (74, 157, 13)


def controller():
    """The controller, on the Controls page's ground, with the ends of the page's callouts that
    reach into it: they come in where the game's picture has them and end at the Xbox's sticks and
    buttons."""
    s, c = surface(PAD_W, PAD_H)
    c.set_source_rgb(*GROUND)
    c.paint()

    # The triggers, under the body.
    for side in (0, 1):
        c.save()
        if side:
            c.translate(PAD_W - 2, 0)
            c.scale(-1, 1)
        c.move_to(17, 22)
        c.curve_to(20, 6, 27, 1.5, 40, 1.5)
        c.curve_to(52, 1.5, 57, 8, 60, 22)
        c.close_path()
        outlined(c, (0.27, 0.27, 0.28))
        c.restore()

    # The body: two lobes, the grips, the waist between them.
    c.move_to(111, 25)
    c.curve_to(88, 25, 76, 22, 62, 15)
    c.curve_to(44, 6, 22, 9, 13, 28)
    c.curve_to(4, 48, 0, 82, 3, 106)
    c.curve_to(5, 126, 17, 133, 31, 128)
    c.curve_to(46, 122, 52, 108, 68, 105)
    c.curve_to(84, 103, 96, 104, 111, 104)
    c.curve_to(126, 104, 138, 103, 154, 105)
    c.curve_to(170, 108, 176, 122, 191, 128)
    c.curve_to(205, 133, 217, 126, 219, 106)
    c.curve_to(222, 82, 218, 48, 209, 28)
    c.curve_to(200, 9, 178, 6, 160, 15)
    c.curve_to(146, 22, 134, 25, 111, 25)
    c.close_path()
    outlined(c, BODY, 2)

    # The jewel.
    c.arc(111, 62, 15, 0, 7)
    outlined(c, (0.24, 0.24, 0.25))
    g = cairo.RadialGradient(107, 57, 1, 111, 62, 12)
    g.add_color_stop_rgb(0, 0.72, 0.92, 0.42)
    g.add_color_stop_rgb(1, 0.20, 0.45, 0.08)
    c.arc(111, 62, 11.5, 0, 7)
    c.set_source(g)
    c.fill()

    # Back and Start.
    for x in (88, 134):
        c.save()
        c.translate(x, 40)
        c.scale(1, 0.62)
        c.new_path()
        c.arc(0, 0, 6.5, 0, 7)
        c.restore()
        outlined(c, (0.22, 0.22, 0.23), 1)

    # The callouts to the sticks, over the grips, before the sticks.
    c.set_source_rgb(*CALLOUT)
    c.set_line_width(1)
    c.move_to(71.5, PAD_H)
    c.line_to(71.5, 114.5)
    c.line_to(38.5, 114.5)
    c.line_to(38.5, 60)
    c.stroke()
    c.move_to(149.5, PAD_H)
    c.line_to(149.5, 90)
    c.stroke()

    stick(c, 38, 47, 18)
    stick(c, 149, 84, 16)

    # The D-pad.
    x, y, a, b = 72, 82, 15, 5
    c.new_path()
    c.arc(x, y, 18, 0, 7)
    outlined(c, (0.36, 0.36, 0.37), 1)
    for i, (px, py) in enumerate(((-b, -a), (b, -a), (b, -b), (a, -b), (a, b), (b, b), (b, a), (-b, a),
                                  (-b, b), (-a, b), (-a, -b), (-b, -b))):
        (c.line_to if i else c.move_to)(x + px, y + py)
    c.close_path()
    outlined(c, (0.19, 0.19, 0.20), 1)

    # The face buttons, and White and Black under them.
    for letter, bx, by in (("Y", 179, 25), ("X", 159, 43), ("B", 199, 43), ("A", 179, 61)):
        face_button(c, letter, bx, by, 9)
    for bx, by, fill in ((183, 86, (0.88, 0.88, 0.88)), (197, 77, (0.05, 0.05, 0.05))):
        c.new_path()
        c.arc(bx, by, 5, 0, 7)
        outlined(c, fill, 1.2, (0.20, 0.20, 0.21))

    # The callouts to Back, Start and the face buttons, each on from where the page has it.
    c.set_source_rgb(*CALLOUT)
    c.set_line_width(1)
    for points in (((88.5, 0), (88.5, 37)), ((133.5, 0), (133.5, 37)), ((159.5, 0), (159.5, 34)),
                   ((PAD_W, 23.5), (189, 23.5)), ((PAD_W, 43.5), (209, 43.5)), ((PAD_W, 69.5), (187, 69.5))):
        c.move_to(*points[0])
        c.line_to(*points[1])
        c.stroke()
    return s


def shade(c, w, h, centre, edge):
    """The previews' ground: lighter in the middle."""
    g = cairo.RadialGradient(w * 0.5, h * 0.45, 5, w * 0.5, h * 0.5, w * 0.72)
    g.add_color_stop_rgb(0, *centre)
    g.add_color_stop_rgb(1, *edge)
    c.set_source(g)
    c.paint()


def controls_preview():
    """The Controls page's preview: the right side of the controller, close."""
    s, c = surface(147, 133)
    shade(c, 147, 133, (0.08, 0.11, 0.17), (0.02, 0.03, 0.05))
    c.move_to(-4, 30)
    c.curve_to(20, 30, 32, 26, 48, 16)
    c.curve_to(72, 2, 112, 4, 126, 30)
    c.curve_to(140, 58, 146, 104, 143, 140)
    c.line_to(-4, 140)
    c.close_path()
    outlined(c, (0.30, 0.30, 0.31), 2.5, (0.06, 0.06, 0.07))
    c.save()
    c.translate(20, 50)
    c.scale(1, 0.62)
    c.new_path()
    c.arc(0, 0, 9, 0, 7)
    c.restore()
    outlined(c, (0.15, 0.15, 0.16), 1.5)
    stick(c, 42, 106, 25)
    for letter, x, y in (("Y", 88, 32), ("X", 62, 58), ("B", 114, 58), ("A", 88, 84)):
        face_button(c, letter, x, y, 13)
    for x, y, fill in ((97, 116, (0.80, 0.80, 0.80)), (118, 104, (0.04, 0.04, 0.04))):
        c.new_path()
        c.arc(x, y, 7.5, 0, 7)
        outlined(c, fill, 1.6, (0.14, 0.14, 0.15))
    return s


def disk_preview(saving):
    """The Save or the Load preview: the hard disk, and an arrow into it or out of it."""
    w, h = 146, 133
    s, c = surface(w, h)
    if saving:
        shade(c, w, h, (0.12, 0.19, 0.28), (0.02, 0.04, 0.07))
        fill, line = (0.18, 0.33, 0.52), (0.62, 0.76, 0.88)
    else:
        shade(c, w, h, (0.28, 0.14, 0.16), (0.08, 0.03, 0.04))
        fill, line = (0.55, 0.24, 0.20), (0.90, 0.66, 0.60)
    c.save()
    c.translate(41, 10)
    c.scale(1.72, 1.72)
    draw_disk(c)
    c.restore()
    c.save()
    if not saving:
        c.translate(56, 0)
        c.scale(-1, 1)
    c.move_to(9, 57)
    for x, y in ((25, 57), (25, 43), (47, 69), (25, 95), (25, 81), (9, 81)):
        c.line_to(x, y)
    c.close_path()
    c.restore()
    outlined(c, fill, 2, line)
    return s


def pixels(s):
    """The surface as rows of (r, g, b)."""
    return [(v & 255, v >> 8 & 255, v >> 16 & 255) for v in texels(s)]


def palettised(s, clear=None):
    """A picture as at most 255 colours: (the colours as texels, an index a texel). Colour 0 is a
    texel left alone: those for which `clear` is true."""
    from PIL import Image
    w, h = s.get_width(), s.get_height()
    im = Image.new("RGB", (w, h))
    im.putdata(pixels(s))
    q = im.quantize(255, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    p = q.getpalette()
    p += [0] * (255 * 3 - len(p))
    colours = [0] + [0xFF000000 | p[3 * i + 2] << 16 | p[3 * i + 1] << 8 | p[3 * i] for i in range(255)]
    index = [0 if clear and clear(i % w, i // w) else v + 1 for i, v in enumerate(q.tobytes())]
    return colours, index


def in_gap(x, y):
    return GAP[0] <= x < GAP[1] and y < GAP[2]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--preview")
    args = ap.parse_args()
    # In the fonts' order of cells: Cross, Square, Triangle, Circle, L1, L2, R1, R2.
    cells = [
        round_button("A", (0.10, 0.34, 0.04), (0.24, 0.60, 0.10), (0.50, 0.82, 0.28), (1, 1, 1, 1)),
        round_button("X", (0.05, 0.14, 0.45), (0.12, 0.30, 0.74), (0.38, 0.58, 0.95), (1, 1, 1, 1)),
        # Brighter than the rest: the prompts in play ("Go to ...") print the cells as they are, and
        # it looked dull there. Its middle is flatter, for the letter to show in the menus.
        round_button("Y", (0.48, 0.33, 0.00), (0.72, 0.53, 0.03), (0.80, 0.62, 0.10), (1, 1, 1, 1)),
        round_button("B", (0.42, 0.03, 0.03), (0.72, 0.10, 0.08), (0.94, 0.38, 0.32), (1, 1, 1, 1)),
        trigger("L"),
        small_button((0.04, 0.04, 0.04), (0.50, 0.50, 0.50)),
        trigger("R"),
        small_button((0.70, 0.70, 0.70), (0.20, 0.20, 0.20)),
    ]
    pictures = [("kButtonCells", cells), ("kDiskIcon", [hard_disk()])]
    lines = ["// Written by port/xbox/tools/make_icons.py: do not edit. Texels 0xAABBGGRR, alpha 255 opaque."]
    for name, surfaces in pictures:
        light = TEXT_LIGHT if name == "kButtonCells" else 1.0
        t = [v for i, s in enumerate(surfaces)
             for v in texels(s, 1.0 if name == "kButtonCells" and i == Y_CELL else light)]
        lines.append(f"static const std::uint32_t {name}[{len(t)}] = {{")
        lines += ["    " + ",".join("0x%Xu" % v for v in t[i:i + 12]) + "," for i in range(0, len(t), 12)]
        lines.append("};")
    for name, picture, clear in (("kController", controller(), in_gap), ("kControlsPreview", controls_preview(), None),
                                 ("kSavePreview", disk_preview(True), None),
                                 ("kLoadPreview", disk_preview(False), None)):
        colours, index = palettised(picture, clear)
        lines.append(f"static const std::uint32_t {name}Colours[256] = {{")
        lines += ["    " + ",".join("0x%Xu" % v for v in colours[i:i + 12]) + "," for i in range(0, 256, 12)]
        lines.append("};")
        lines.append(f"static const std::uint8_t {name}[{len(index)}] = {{")
        lines += ["    " + ",".join(map(str, index[i:i + 32])) + "," for i in range(0, len(index), 32)]
        lines.append("};")
    OUT.write_text("\n".join(lines) + "\n")
    if args.preview:
        s, c = surface(450, 16 + 64 + 134 + 134)
        c.set_source_rgb(0.24, 0.24, 0.35)
        c.paint()
        for i, cell in enumerate(cells):
            c.set_source_surface(cell, 24 * i, 0)
            c.paint()
        c.set_source_surface(pictures[1][1][0], 0, 16)
        c.paint()
        for picture, x, y in ((controller(), 0, 81), (controls_preview(), 0, 214), (disk_preview(True), 149, 214),
                              (disk_preview(False), 298, 214)):
            c.set_source_surface(picture, x, y)
            c.paint()
        s.write_to_png(args.preview)


if __name__ == "__main__":
    main()
