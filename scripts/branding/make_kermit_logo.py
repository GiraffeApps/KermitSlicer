#!/usr/bin/env python3
"""Generate the KermitSlicer logo assets in resources/images.

The files keep their OrcaSlicer* names so every code path that loads them
picks up the new artwork unchanged. Text is converted to outlines because the
app's SVG renderer (nanosvg) cannot draw <text>.

Needs: pip install cairosvg pillow fonttools; Inter Bold (fonts-inter).
Run from the repository root: python3 scripts/branding/make_kermit_logo.py
"""
import io
import os
import sys

import cairosvg
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen
from fontTools.ttLib import TTFont
from PIL import Image

OUT = os.path.join("resources", "images")
FONT = os.environ.get("KERMIT_FONT", "/usr/share/fonts/opentype/inter/Inter-Bold.otf")

GREEN_TOP = "#86D35A"
GREEN_BOTTOM = "#2E8B3A"
GREEN_TEXT = "#3FA344"
GREY_TEXT_LIGHT = "#8C8C8C"
GREY_TEXT_DARK = "#B5B5B5"


def mark(x, y, size, uid, grey=False, tile=True):
    """The frog mark: two eyes sitting on three stacked print layers, on a rounded tile.
    Drawn in a 64x64 box and placed at (x, y) scaled to `size`."""
    s = size / 64.0
    top, bottom = ("#BDBDBD", "#6E6E6E") if grey else (GREEN_TOP, GREEN_BOTTOM)
    layers = ("#F2F2F2", "#DADADA", "#C2C2C2") if grey else ("#EEFBE4", "#CDEFB8", "#A9DE8A")
    pupil = "#3A3A3A" if grey else "#163A1A"
    rim = "#5A5A5A" if grey else "#1F5E27"
    parts = []
    if tile:
        parts.append(f'<rect width="64" height="64" rx="14" ry="14" fill="url(#{uid})"/>')
    parts += [
        f'<rect x="10" y="31" width="44" height="7.5" rx="3.75" fill="{layers[0]}"/>',
        f'<rect x="14" y="40.5" width="36" height="7.5" rx="3.75" fill="{layers[1]}"/>',
        f'<rect x="19" y="50" width="26" height="7.5" rx="3.75" fill="{layers[2]}"/>',
        f'<circle cx="21" cy="20" r="9.5" fill="{rim}"/>',
        f'<circle cx="43" cy="20" r="9.5" fill="{rim}"/>',
        f'<circle cx="21" cy="20" r="7.5" fill="#FFFFFF"/>',
        f'<circle cx="43" cy="20" r="7.5" fill="#FFFFFF"/>',
        f'<circle cx="22.5" cy="21" r="3.6" fill="{pupil}"/>',
        f'<circle cx="44.5" cy="21" r="3.6" fill="{pupil}"/>',
        f'<circle cx="23.6" cy="19.6" r="1.1" fill="#FFFFFF"/>',
        f'<circle cx="45.6" cy="19.6" r="1.1" fill="#FFFFFF"/>',
    ]
    grad = (f'<linearGradient id="{uid}" x1="0" y1="0" x2="0" y2="64" gradientUnits="userSpaceOnUse">'
            f'<stop offset="0" stop-color="{top}"/><stop offset="1" stop-color="{bottom}"/></linearGradient>')
    body = f'<g transform="translate({x:.2f},{y:.2f}) scale({s:.5f})">' + "".join(parts) + "</g>"
    return grad, body


_font = None


def text_path(text, x, y, height, fill):
    """Outline `text` with its cap height scaled to `height`, baseline at y. Returns (svg, width)."""
    global _font
    if _font is None:
        _font = TTFont(FONT)
    gs = _font.getGlyphSet()
    cmap = _font.getBestCmap()
    cap = _font["OS/2"].sCapHeight or _font["head"].unitsPerEm * 0.7
    k = height / cap
    pen = SVGPathPen(gs)
    adv = 0.0
    for ch in text:
        g = cmap[ord(ch)]
        gs[g].draw(TransformPen(pen, (k, 0, 0, -k, x + adv * k, y)))
        adv += gs[g].width
    return f'<path d="{pen.getCommands()}" fill="{fill}"/>', adv * k


def svg(w, h, defs, body):
    return (f'<?xml version="1.0" encoding="UTF-8"?><svg xmlns="http://www.w3.org/2000/svg" '
            f'width="{w}" height="{h}" viewBox="0 0 {w} {h}"><defs>{"".join(defs)}</defs>{"".join(body)}</svg>\n')


def write(name, content):
    with open(os.path.join(OUT, name), "w", encoding="utf-8") as f:
        f.write(content)


def icon_svg(size=64, grey=False, tile=True, pad=0.0):
    g, b = mark(pad, pad, size - 2 * pad, "kg", grey, tile)
    return svg(size, size, [g], [b])


def png(svg_text, size):
    return Image.open(io.BytesIO(cairosvg.svg2png(bytestring=svg_text.encode(), output_width=size, output_height=size)))


def two_line_wordmark(x, y_top, line_h, gap, grey_fill):
    """'Kermit' over 'Slicer', left-aligned at x. Returns (svg parts, width)."""
    a, wa = text_path("Kermit", x, y_top + line_h, line_h, GREEN_TEXT)
    b, wb = text_path("Slicer", x, y_top + 2 * line_h + gap, line_h, grey_fill)
    return [a, b], max(wa, wb)


def main():
    if not os.path.isdir(OUT):
        sys.exit("run from the repository root")

    # Plain marks.
    write("OrcaSlicer.svg", icon_svg(64))
    write("OrcaSlicer_gradient.svg", icon_svg(1024))
    write("OrcaSlicer_gradient_narrow.svg", icon_svg(1024))
    write("OrcaSlicer_gray.svg", icon_svg(1024, grey=True))
    # Circle badge used on the home page and in the MCP tool list.
    g, b = mark(240, 240, 800, "kg")
    write("OrcaSlicer_gradient_circle.svg",
          svg(1280, 1280, [g], ['<circle cx="640" cy="640" r="640" fill="#F7F7F7"/>', b]))

    # Splash (480x480): mark on top, two-line wordmark below, centred.
    for name, grey_fill in (("splash_logo.svg", GREY_TEXT_LIGHT), ("splash_logo_dark.svg", GREY_TEXT_DARK)):
        g, b = mark(169, 79, 142, "kg")
        _, w = two_line_wordmark(0, 0, 40, 18, grey_fill)
        words, _ = two_line_wordmark(240 - w / 2, 262, 40, 18, grey_fill)
        write(name, svg(480, 480, [g], [b] + words))

    # Horizontal lockups.
    for name, grey_fill in (("OrcaSlicer_horizontal_light.svg", GREY_TEXT_LIGHT),
                            ("OrcaSlicer_horizontal_dark.svg", GREY_TEXT_DARK)):
        g, b = mark(0, 0, 80, "kg")
        words, w = two_line_wordmark(96, 10, 26, 8, grey_fill)
        write(name, svg(214, 80, [g], [b] + words))
    for name, grey_fill in (("OrcaSlicer_about.svg", GREY_TEXT_LIGHT), ("OrcaSlicer_about_dark.svg", GREY_TEXT_DARK)):
        g, b = mark(20, 21, 80.5, "kg")
        words, w = two_line_wordmark(116, 28, 30, 10, grey_fill)
        write(name, svg(560, 125, [g], [b] + words +
                        ['<rect x="20" y="123" width="520" height="2" fill="%s"/>' % GREEN_TEXT]))

    # Logo on the Custom printers' bed (resources/profiles/Custom), drawn at the bed's front edge.
    corners = ('<path d="M511.15,502.65c0,4.7-3.81,8.5-8.5,8.5h-10.07v.85h19.42v-19.42h-.85v10.07Z"/>'
               '<path d="M9.35,511.15c-4.7,0-8.5-3.81-8.5-8.5v-10.07h-.85v19.42h19.42v-.85h-10.07Z"/>'
               '<path d="M.85,9.35C.85,4.65,4.65.85,9.35.85h10.07V0H0v19.42h.85v-10.07Z"/>'
               '<path d="M502.65.85c4.7,0,8.5,3.81,8.5,8.5v10.07h.85V0h-19.42v.85h10.07Z"/>')
    g, b = mark(0, 0, 52.46, "kg")
    a, wa = text_path("Kermit", 0, 0, 17, GREEN_TOP)
    _, wb = text_path("Slicer", 0, 0, 17, "#E9E9E9")
    x0 = 256 - (52.46 + 10 + max(wa, wb)) / 2
    g, b = mark(x0, 441.26, 52.46, "kg")
    a, _ = text_path("Kermit", x0 + 62.46, 441.26 + 21, 17, GREEN_TOP)
    c, _ = text_path("Slicer", x0 + 62.46, 441.26 + 46, 17, "#E9E9E9")
    bed = svg(512, 512, [g], ['<rect width="512" height="512" fill="none"/>', b, a, c,
                              '<g fill="%s">%s</g>' % (GREEN_TOP, corners)])
    with open(os.path.join("resources", "profiles", "Custom", "orcaslicer_bed_texture.svg"), "w", encoding="utf-8") as f:
        f.write(bed.replace('width="512" height="512"', 'width="180.62mm" height="180.62mm"', 1))

    # Raster icons.
    icon = icon_svg(64)
    for name, size in (("OrcaSlicer.png", 154), ("OrcaSlicerTitle.png", 154), ("OrcaSlicer_154.png", 154),
                       ("OrcaSlicer_128px.png", 128), ("OrcaSlicer-mac_128px.png", 128), ("OrcaSlicer_192px.png", 192),
                       ("OrcaSlicer_32px.png", 32), ("OrcaSlicer_64.png", 64)):
        png(icon, size).save(os.path.join(OUT, name))
    png(icon_svg(64, grey=True), 192).save(os.path.join(OUT, "OrcaSlicer_192px_grayscale.png"))
    png(icon_svg(64, tile=False), 192).save(os.path.join(OUT, "OrcaSlicer_192px_transparent.png"))
    title = Image.new("RGBA", (184, 184), (0, 0, 0, 0))
    title.paste(png(icon, 154), (15, 15))
    title.save(os.path.join(OUT, "OrcaSlicer_154_title.png"))

    big = png(icon, 1024)
    ico_sizes = [(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)]
    for name in ("OrcaSlicer.ico", "OrcaSlicerTitle.ico", "OrcaSlicer-mac_256px.ico"):
        big.save(os.path.join(OUT, name), sizes=ico_sizes)
    big.save(os.path.join(OUT, "OrcaSlicer.icns"))


if __name__ == "__main__":
    main()
