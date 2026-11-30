#!/usr/bin/env python3
"""Regenerate the Blueprint Board icon with Pillow (tested with 10.4.0).

Run this script after editing the geometry or palette. Builds use the checked-in
ICO directly; Python and Pillow are only for authoring.
"""

from math import hypot
from pathlib import Path

from PIL import Image, ImageColor, ImageDraw

TOP = "#437BF0"
BOTTOM = "#1948B0"
ACCENT = "#74F0FF"
WHITE = "#FAFCFF"
SIZES = (16, 20, 24, 32, 40, 48, 64, 96, 256)


def small_icon():
    """Snap the title-bar version to the 16 px grid instead of downscaling."""
    tile = Image.new("RGBA", (16, 16))
    draw = ImageDraw.Draw(tile)
    draw.rounded_rectangle((0, 0, 15, 15), radius=3, fill=BOTTOM)
    draw.rounded_rectangle((1, 1, 14, 14), radius=2, fill=TOP)
    draw.rectangle((3, 4, 12, 11), outline="#FBFDFF")
    draw.line((3, 6, 12, 6), fill="#FBFDFF")
    draw.line((5, 6, 5, 11), fill="#FBFDFF")
    draw.rectangle((8, 8, 10, 9), fill=ACCENT)
    return tile


def lerp(a, b, t):
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def blueprint_board():
    """Draw at 3× the 128-unit design grid for smooth edges in large frames."""
    scale = 3
    size = 128 * scale
    top, bottom = ImageColor.getrgb(TOP), ImageColor.getrgb(BOTTOM)
    tile = Image.new("RGBA", (size, size))
    pixels = tile.load()
    for y in range(size):
        ty = y / (size - 1)
        for x in range(size):
            tx = x / (size - 1)
            base = lerp(top, bottom, .88 * ty + .12 * tx)
            light = .10 * max(0, 1 - 1.55 * hypot(tx - .23, ty - .04))
            pixels[x, y] = lerp(base, (255, 255, 255), light) + (255,)

    mask = Image.new("L", tile.size)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, size - 1, size - 1), radius=28 * scale, fill=255)
    tile.putalpha(mask)

    art = Image.new("RGBA", tile.size)
    draw = ImageDraw.Draw(art)

    def round_rect(box, radius, fill=None, outline=None, width=1):
        draw.rounded_rectangle(tuple(round(v * scale) for v in box), radius=int(radius * scale),
                               fill=fill, outline=outline, width=round(width * scale))

    def line(box, fill, width):
        draw.line(tuple(round(v * scale) for v in box), fill=fill, width=round(width * scale))

    round_rect((.7, .7, 127, 127), 27, outline=(12, 19, 42, 48), width=1.1)
    round_rect((2.1, 2.1, 125.9, 125.9), 26, outline=(255, 255, 255, 63), width=.9)
    round_rect((25, 30, 103, 97), 10, fill=(11, 41, 117, 57), outline=WHITE, width=4.7)
    line((28, 46, 100, 46), WHITE, 4.2)
    line((49, 47, 49, 94), WHITE, 4)
    for y, right in ((59, 42), (68, 39), (77, 42)):
        line((33, y, right, y), "#B7D2FF", 3)
    for x in (35, 42):
        draw.ellipse(tuple(round(v * scale) for v in (x - 1.6, 36.4, x + 1.6, 39.6)), fill="#9DEAFF")
    round_rect((61, 58, 91, 84), 4, fill=(128, 248, 255, 40), outline=ACCENT, width=2.5)
    for x, y in ((62, 59), (90, 59), (90, 83), (62, 83)):
        round_rect((x - 2.5, y - 2.5, x + 2.5, y + 2.5), 1.1, fill=ACCENT)
    return Image.alpha_composite(tile, art)


if __name__ == "__main__":
    board = blueprint_board()
    sizes = [(n, n) for n in SIZES]
    frames = [small_icon()] + [board.resize(size, Image.Resampling.LANCZOS) for size in sizes[1:]]
    frames[-1].save(Path(__file__).with_name("vgui_ui_designer.ico"), sizes=sizes, append_images=frames[:-1])
