#!/usr/bin/env python3
"""Regenerate control-palette.rgba from Twemoji (requires Pillow and curl)."""

from concurrent.futures import ThreadPoolExecutor
from io import BytesIO
from pathlib import Path
from subprocess import check_output

BASE = "https://raw.githubusercontent.com/jdecked/twemoji/v15.0.3/assets/72x72/"
SIZE = 24
# Keep this order in sync with control_icon_types in ui_designer_workbench.cpp.
CODEPOINTS = (
    "1f4e6", "1f3f7", "1f532", "2328", "1f5bc", "1f308", "2611", "1f518", "1f51b",
    "1f39a", "1f4ca", "2796", "1f4cb", "1f333", "1f4dc", "1f5c2", "2194", "1f4d1", "1f9e9",
)


def pixels(codepoint):
    from PIL import Image

    data = check_output(["curl", "--fail", "--silent", "--show-error", "--location", "--max-time", "20", f"{BASE}{codepoint}.png"])
    with Image.open(BytesIO(data)) as image:
        tile = image.convert("RGBA").resize((SIZE, SIZE), Image.Resampling.LANCZOS)
    # The original ON arrow and minus are near black on the dark palette.
    if codepoint in {"1f51b", "2796"}:
        alpha = tile.getchannel("A")
        tile = Image.new("RGBA", tile.size, "#5686B6")
        tile.putalpha(alpha)
    return tile.tobytes()


def combo_tile():
    """Draw a drop-down box tile (no external artwork) to append to the atlas."""
    from math import hypot

    samples = 4
    rgba = bytearray(SIZE * SIZE * 4)
    color = (235, 242, 250)
    for y in range(SIZE):
        for x in range(SIZE):
            hits = 0
            for sy in range(samples):
                for sx in range(samples):
                    px, py = x + (sx + .5) / samples, y + (sy + .5) / samples
                    qx, qy = abs(px - 12.0) - 7.0, abs(py - 12.0) - 5.0
                    dist = hypot(max(qx, 0), max(qy, 0)) + min(max(qx, qy), 0) - 2.0
                    box = -1.4 <= dist <= 0.2
                    chevron = 14.0 <= px <= 18.0 and abs((py - 12.0) - (px - 14.0) * .9) <= 1.0
                    if box or chevron:
                        hits += 1
            offset = (y * SIZE + x) * 4
            rgba[offset:offset + 4] = bytes((*color, round(230 * hits / (samples * samples))))
    return bytes(rgba)


if __name__ == "__main__":
    with ThreadPoolExecutor(max_workers=6) as pool:
        atlas = b"".join(pool.map(pixels, CODEPOINTS)) + combo_tile()
    Path(__file__).with_name("control-palette.rgba").write_bytes(atlas)
