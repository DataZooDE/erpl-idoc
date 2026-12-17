#!/usr/bin/env python3
"""Generate the README header banner (docs/readme/header.svg) in the erpl design system.

erpl.io's tokens: yellow #fff100, green #1a9988, black #000, grey #f5f5f5, white; 2-3px black
borders with hard offset shadows; Inter for text and JetBrains Mono for code; code on a dark
terminal block. The erpl duck (erpl-logo.png, from erpl.io) is embedded.

Text is converted to outlined glyphs with fontTools, so the SVG renders the same on GitHub without
web fonts. Pass the font files (TTF/OTF/WOFF: Inter 400/700, JetBrains Mono 400/700, e.g. from
Google Fonts, as erpl.io loads them) via FONT_DIR:

    FONT_DIR=/path/to/fonts uv run --with fonttools python docs/readme/make_header.py
"""
import base64
import os

from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen
from fontTools.ttLib import TTFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT_DIR = os.path.expanduser(os.environ.get("FONT_DIR", "~/.local/share/fonts"))

# erpl.io (--erpl-* custom properties and the landing page's terminal block)
YELLOW, GREEN, BLACK, GREY, WHITE = "#fff100", "#1a9988", "#000000", "#f5f5f5", "#ffffff"
TEXT, TEXT2 = "#1f2937", "#6b7280"
TERM_BG, TERM_BAR, TERM_FG, TERM_MUTED = "#0d1117", "#161b22", "#e6edf3", "#6e7681"
TERM_GREEN, TERM_BLUE, DOT_R, DOT_Y, DOT_G = "#7ee787", "#79c0ff", "#ff5f56", "#ffbd2e", "#27c93f"

TITLE = "erpl-idoc · SAP IDocs in DuckDB, in plain SQL"
DESC = (
    "The erpl duck logo and the erpl-idoc wordmark with the line 'SAP IDocs in DuckDB, in plain SQL' "
    "and the verbs read, build, validate, send, monitor. Beside it, the records of an IDoc file in a "
    "terminal window and an arrow to the table sap_idoc_read_segment makes of the item segments: item "
    "number, quantity and unit."
)


def _font(*names):
    for root, _, files in os.walk(FONT_DIR):
        for n in names:
            if n in files:
                return TTFont(os.path.join(root, n))
    raise SystemExit(f"none of {names} under {FONT_DIR}; set FONT_DIR")


FONTS = {
    "regular": _font("Inter-400.woff", "Inter-Regular.ttf", "Inter-Regular.otf"),
    "bold": _font("Inter-700.woff", "Inter-Bold.ttf", "Inter-Bold.otf"),
    "mono": _font("JetBrainsMono-400.woff", "JetBrainsMono-Regular.ttf"),
    "monobold": _font("JetBrainsMono-700.woff", "JetBrainsMono-Bold.ttf"),
}


def text(s, x, y, size, color, font="regular"):
    """One line of text as a filled path; (x, y) is the left end of the baseline. Returns (svg, width)."""
    f = FONTS[font]
    scale = size / f["head"].unitsPerEm
    glyphs, cmap, hmtx = f.getGlyphSet(), f.getBestCmap(), f["hmtx"]
    pen = SVGPathPen(glyphs)
    advance = 0
    for ch in s:
        name = cmap.get(ord(ch), ".notdef")
        glyphs[name].draw(TransformPen(pen, (scale, 0, 0, -scale, x + advance * scale, y)))
        advance += hmtx[name][0]
    d = pen.getCommands()
    return (f'<path fill="{color}" d="{d}"/>' if d else ""), advance * scale


def width(s, size, font="regular"):
    f = FONTS[font]
    cmap, hmtx = f.getBestCmap(), f["hmtx"]
    return sum(hmtx[cmap.get(ord(c), ".notdef")][0] for c in s) * size / f["head"].unitsPerEm


def run(parts, x, y, size, font="regular"):
    out = []
    for s, color in parts:
        svg, w = text(s, x, y, size, color, font)
        out.append(svg)
        x += w
    return "".join(out), x


def card(x, y, w, h, fill, r=10, border=3, shadow=5):
    """A neo-brutalist card: black border and a hard offset shadow."""
    return (
        f'<rect x="{x + shadow}" y="{y + shadow}" width="{w}" height="{h}" rx="{r}" fill="{BLACK}"/>'
        f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{r}" fill="{fill}" stroke="{BLACK}" '
        f'stroke-width="{border}"/>'
    )


def build():
    W, H = 1200, 256
    el = [card(6, 6, W - 18, H - 18, GREY, r=14, shadow=6)]

    # --- left: duck, wordmark, tagline, verbs
    with open(os.path.join(HERE, "erpl-logo.png"), "rb") as fh:
        logo = base64.b64encode(fh.read()).decode()
    el.append(f'<image x="26" y="52" width="140" height="140" href="data:image/png;base64,{logo}"/>')
    L = 172
    el.append(text("DataZoo · erpl family", L + 2, 64, 14, TEXT2, "bold")[0])
    erpl_svg, w_erpl = text("erpl", L, 124, 56, BLACK, "bold")
    el.append(erpl_svg)
    x = L + w_erpl
    w_idoc = width("idoc", 56, "bold")
    # "idoc" on a yellow highlighter box, as erpl.io marks its products
    el.append(card(x + 8, 78, w_idoc + 20, 58, YELLOW, r=8, border=3, shadow=4))
    el.append(text("idoc", x + 18, 124, 56, BLACK, "bold")[0])
    el.append(text("SAP IDocs in DuckDB, in plain SQL.", L + 2, 168, 22, TEXT)[0])
    x = L + 2
    for v in ["read", "build", "validate", "send", "monitor"]:
        w = width(v, 13, "bold") + 18
        el.append(card(x, 184, w, 26, WHITE, r=6, border=2, shadow=2))
        el.append(text(v, x + 9, 202, 13, BLACK, "bold")[0])
        x += w + 9

    # --- panel A: the IDoc file in a terminal block
    ax, ay, aw, ah = 590, 26, 270, 190
    el.append(card(ax, ay, aw, ah, TERM_BG, r=12, border=3, shadow=5))
    el.append(
        f'<path d="M {ax + 1.5} {ay + 30} V {ay + 12} a 10.5 10.5 0 0 1 10.5 -10.5 H {ax + aw - 12} '
        f'a 10.5 10.5 0 0 1 10.5 10.5 V {ay + 30} Z" fill="{TERM_BAR}"/>'
        f'<line x1="{ax + 1.5}" y1="{ay + 30}" x2="{ax + aw - 1.5}" y2="{ay + 30}" stroke="#30363d"/>'
    )
    for i, c in enumerate([DOT_R, DOT_Y, DOT_G]):
        el.append(f'<circle cx="{ax + 18 + i * 16}" cy="{ay + 16}" r="5" fill="{c}"/>')
    el.append(text("order.idoc", ax + 78, ay + 20, 11, TERM_MUTED, "mono")[0])
    rows = [
        [("EDI_DC40  ", TERM_BLUE), ("ORDERS05 ", TERM_FG), ("PARTNER01", TERM_MUTED)],
        [("E2EDK01005", TERM_GREEN), (" EUR 20261217", TERM_FG)],
        [("E2EDP01007", TERM_GREEN), (" 000010 ", TERM_FG), ("120 PC", TERM_MUTED)],
        [("E2EDP19001", TERM_GREEN), (" 002 PUMP-4711", TERM_FG)],
        [("E2EDP01007", TERM_GREEN), (" 000020 ", TERM_FG), (" 40 PC", TERM_MUTED)],
        [("E2EDP19001", TERM_GREEN), (" 002 VALVE-0815", TERM_FG)],
    ]
    for i, parts in enumerate(rows):
        el.append(run(parts, ax + 16, ay + 56 + i * 22, 12, "mono")[0])

    # --- arrow
    mid = ay + ah / 2
    el.append(
        f'<line x1="{ax + aw + 14}" y1="{mid}" x2="{ax + aw + 36}" y2="{mid}" stroke="{BLACK}" stroke-width="4"/>'
        f'<path d="M {ax + aw + 34} {mid - 9} L {ax + aw + 47} {mid} L {ax + aw + 34} {mid + 9} Z" fill="{BLACK}"/>'
    )

    # --- panel B: the table, on a white card with a yellow header
    bx, by = ax + aw + 60, ay
    bw, bh = 1166 - bx, ah
    el.append(card(bx, by, bw, bh, WHITE, r=12, border=3, shadow=5))
    el.append(
        f'<path d="M {bx + 1.5} {by + 34} V {by + 12} a 10.5 10.5 0 0 1 10.5 -10.5 H {bx + bw - 12} '
        f'a 10.5 10.5 0 0 1 10.5 10.5 V {by + 34} Z" fill="{YELLOW}"/>'
        f'<line x1="{bx}" y1="{by + 34}" x2="{bx + bw}" y2="{by + 34}" stroke="{BLACK}" stroke-width="3"/>'
    )
    el.append(run([("read_segment(", BLACK), ("'E1EDP01'", BLACK), (")", BLACK)], bx + 16, by + 23, 12, "monobold")[0])
    cols = [(bx + 16, "posex"), (bx + 110, "menge"), (bx + 190, "menee")]
    for cx, name in cols:
        el.append(text(name, cx, by + 62, 12, GREEN, "bold")[0])
    for r, row in enumerate([("000010", "120", "PC"), ("000020", "40", "PC")]):
        y = by + 96 + r * 30
        el.append(f'<line x1="{bx + 12}" y1="{y - 21}" x2="{bx + bw - 12}" y2="{y - 21}" stroke="{BLACK}" stroke-width="1.5"/>')
        for (cx, _), v in zip(cols, row):
            el.append(text(v, cx, y, 13, BLACK, "mono")[0])
    el.append(text("one row per segment, named columns", bx + 16, by + bh - 16, 11, TEXT2)[0])

    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" role="img" '
        f'aria-labelledby="title description"><title id="title">{TITLE}</title>'
        f'<desc id="description">{DESC}</desc>{"".join(el)}</svg>\n'
    )


if __name__ == "__main__":
    out = os.path.join(HERE, "header.svg")
    with open(out, "w") as fh:
        fh.write(build())
    print(f"wrote {out} ({os.path.getsize(out)} bytes)")
