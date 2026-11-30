#!/usr/bin/env python3
"""Build or verify the self-drawn OVG color-glyph fixture."""

import argparse
import hashlib
import io
from pathlib import Path

import fontTools
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.ttLib import TTFont
from fontTools.ttLib.tables.otTables import ExtendMode, PaintFormat


OUTPUT = Path(__file__).with_name("OvgColorGlyphFixture.ttf")
FONTTOOLS_VERSION = "4.61.1"
EXPECTED_SHA256 = "f1fa6a2202527fba1bba0fa60b57222046d85a76ac8d0ba8d21b3847d4662036"
FAMILY = "OVG Color Glyph Fixture"
COPYRIGHT = "Copyright (c) 2026 hua"
TIMESTAMP = 3_785_529_600  # 2023-12-16 00:00:00 UTC, in seconds since 1904-01-01.
UPEM = 1000
ADVANCE = 1000
A_ADVANCE = 600
INK = (100, 0, 900, 700)
CMAP = {0x41: "A", 0x1F600: "emojiGradient", 0x1F603: "emojiLayers", 0x1F604: "emojiEmpty"}
RED, BLUE, GREEN = range(3)
PALETTE = [(255, 0, 0, 255), (0, 0, 255, 255), (0, 255, 0, 255)]


def outline(*contours):
    pen = TTGlyphPen(None)
    for first, *rest in contours:
        pen.moveTo(first)
        for point in rest:
            pen.lineTo(point)
        pen.closePath()
    return pen.glyph()


def rectangle(x0, y0, x1, y1):
    return outline(((x0, y0), (x0, y1), (x1, y1), (x1, y0)))


def solid(index):
    return {"Format": PaintFormat.PaintSolid, "PaletteIndex": index, "Alpha": 1.0}


def paint_glyph(glyph, fill):
    return {"Format": PaintFormat.PaintGlyph, "Glyph": glyph, "Paint": fill}


def layers(*paints):
    return {"Format": PaintFormat.PaintColrLayers, "Layers": paints}


def build():
    glyphs = {
        ".notdef": outline(),
        # A clockwise outer contour and a counterclockwise hole.
        "A": outline(((100, 0), (325, 700), (675, 700), (900, 0), (700, 0),
                      (650, 160), (350, 160), (300, 0)),
                     ((407, 340), (593, 340), (535, 525), (465, 525))),
        "emojiGradient": rectangle(*INK),
        "emojiLayers": rectangle(*INK),
        "emojiEmpty": outline(),
        "colorBox": rectangle(*INK),
        "v0Accent": rectangle(300, 200, 700, 500),
        "v1Accent": rectangle(400, 200, 600, 440),
        "emptyAccent": rectangle(550, 350, 800, 600),
    }

    fb = FontBuilder(UPEM)
    head = fb.font["head"]
    head.created = head.modified = TIMESTAMP
    fb.setupGlyphOrder(list(glyphs))
    fb.setupCharacterMap(CMAP)
    fb.setupGlyf(glyphs)
    fb.setupHorizontalMetrics({
        name: (A_ADVANCE if name == "A" else ADVANCE, glyph.xMin if glyph.numberOfContours else 0)
        for name, glyph in glyphs.items()
    })
    fb.setupHorizontalHeader(ascent=800, descent=-200)
    fb.setupNameTable({
        "copyright": COPYRIGHT,
        "familyName": FAMILY,
        "styleName": "Regular",
        "uniqueFontIdentifier": "OVGColorGlyphFixture-Regular;1.000",
        "fullName": FAMILY + " Regular",
        "psName": "OVGColorGlyphFixture-Regular",
        "version": "Version 1.000",
        "licenseDescription": "MIT License; see the accompanying LICENSE.txt.",
    })
    fb.setupOS2(version=4, fsSelection=0xC0, sTypoAscender=800, sTypoDescender=-200,
                sTypoLineGap=0, usWinAscent=800, usWinDescent=200)
    fb.setupPost()
    fb.setupCPAL([[tuple(channel / 255 for channel in rgba) for rgba in PALETTE]])
    # Leave version unset: forcing version=1 makes FontTools encode all entries as v1.
    fb.setupCOLR({
        "emojiLayers": [("colorBox", RED), ("v0Accent", BLUE)],
        "emojiGradient": layers(
            paint_glyph("colorBox", {
                "Format": PaintFormat.PaintLinearGradient,
                "ColorLine": {
                    "Extend": ExtendMode.PAD,
                    "ColorStop": [{"StopOffset": offset, "PaletteIndex": idx, "Alpha": 1.0}
                                  for offset, idx in ((0.0, RED), (1.0, BLUE))],
                },
                "x0": 300, "y0": 0, "x1": 700, "y1": 0, "x2": 300, "y2": 700,
            }),
            paint_glyph("v1Accent", solid(GREEN)),
        ),
        "emojiEmpty": layers(
            paint_glyph("colorBox", solid(GREEN)),
            paint_glyph("emptyAccent", solid(BLUE)),
        ),
    }, clipBoxes={"emojiGradient": INK, "emojiEmpty": INK})
    with io.BytesIO() as result:
        fb.save(result)
        return result.getvalue()


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def verify(data):
    with TTFont(io.BytesIO(data), checkChecksums=2) as font:
        font.ensureDecompiled()
        head = font["head"]
        require(font.sfntVersion == "\x00\x01\x00\x00" and "fvar" not in font
                and head.unitsPerEm == UPEM and head.created == head.modified == TIMESTAMP,
                "Expected a static TrueType font with fixed UPEM and timestamps")
        require(font.getBestCmap() == CMAP and font.getGlyphOrder()[1:5] == list(CMAP.values()),
                "Unexpected Unicode mapping or mapped glyph IDs")
        glyf = font["glyf"]
        for name in ("A", "emojiGradient", "emojiLayers", "colorBox"):
            glyph = glyf[name]
            require(glyph.numberOfContours > 0
                    and (glyph.xMin, glyph.yMin, glyph.xMax, glyph.yMax) == INK,
                    f"Unexpected outline bounds for {name}")
        gid = font.getGlyphID("emojiEmpty")
        require(glyf["emojiEmpty"].numberOfContours == 0
                and font["loca"][gid] == font["loca"][gid + 1],
                "emojiEmpty must have no glyf data")
        for name in CMAP.values():
            expected = (A_ADVANCE if name == "A" else ADVANCE, 0 if name == "emojiEmpty" else INK[0])
            require(font["hmtx"][name] == expected, f"Unexpected metrics for {name}")

        colr = font["COLR"].table
        require(colr.Version == 1 and colr.BaseGlyphRecordCount == 1
                and colr.LayerRecordCount == 2, "Expected mixed COLR v0/v1 records")
        record = colr.BaseGlyphRecordArray.BaseGlyphRecord[0]
        require((record.BaseGlyph, record.FirstLayerIndex, record.NumLayers) == ("emojiLayers", 0, 2)
                and [(layer.LayerGlyph, layer.PaletteIndex) for layer in colr.LayerRecordArray.LayerRecord]
                == [("colorBox", RED), ("v0Accent", BLUE)], "Unexpected COLR v0 layers")
        records = colr.BaseGlyphList.BaseGlyphPaintRecord
        require([record.BaseGlyph for record in records] == ["emojiGradient", "emojiEmpty"],
                "Unexpected COLR v1 base glyphs")
        for record, accent, fill in zip(records, ("v1Accent", "emptyAccent"),
                                        (PaintFormat.PaintLinearGradient, PaintFormat.PaintSolid)):
            clip = colr.ClipList.clips[record.BaseGlyph]
            require((clip.xMin, clip.yMin, clip.xMax, clip.yMax) == INK, "Unexpected COLR clip box")
            root = record.Paint
            require(root.Format == PaintFormat.PaintColrLayers and root.NumLayers == 2,
                    "Expected two COLR v1 layers")
            paints = colr.LayerList.Paint[root.FirstLayerIndex:root.FirstLayerIndex + root.NumLayers]
            require([(p.Format, p.Glyph, p.Paint.Format) for p in paints]
                    == [(PaintFormat.PaintGlyph, "colorBox", fill),
                        (PaintFormat.PaintGlyph, accent, PaintFormat.PaintSolid)],
                    "Unexpected COLR v1 paints")
        cpal = font["CPAL"]
        require(cpal.version == 0 and
                [[(c.red, c.green, c.blue, c.alpha) for c in palette] for palette in cpal.palettes]
                == [PALETTE], "Unexpected CPAL colors")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="verify without updating the checked-in font")
    args = parser.parse_args()
    require(fontTools.__version__ == FONTTOOLS_VERSION,
            f"Expected FontTools {FONTTOOLS_VERSION}; got {fontTools.__version__}")
    regenerated = build()
    data = OUTPUT.read_bytes() if args.check else regenerated
    verify(data)
    digest = hashlib.sha256(data).hexdigest()
    if args.check:
        require(digest == EXPECTED_SHA256, f"Unexpected SHA-256: {digest}")
        require(data == regenerated, "Regeneration did not reproduce the checked-in font")
    else:
        OUTPUT.write_bytes(data)
    print(f"{OUTPUT.name}: {len(data)} bytes, SHA-256 {digest}")


if __name__ == "__main__":
    main()
