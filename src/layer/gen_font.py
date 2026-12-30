#!/usr/bin/env python3
"""gen_font.py: rewrites the glyph table of font.inc (next to this file) in place: ASCII 32 to 126, one 10x20 cell of
alpha each, DejaVu Sans Mono at 17 px drawn from row 0 of the cell. Needs Pillow and the font in /usr/share/fonts/TTF.
The lines around the table are kept, and with them the Bitstream Vera notice at the top of font.inc, which the
font's license requires in every copy."""
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

inc = Path(__file__).resolve().parent / "font.inc"
font = ImageFont.truetype("/usr/share/fonts/TTF/DejaVuSansMono.ttf", 17)
lines = inc.read_text().split("\n")
first = next(i for i, l in enumerate(lines) if l.startswith("static const")) + 1
for k in range(95):
    assert lines[first + k].startswith("{"), f"font.inc line {first + k + 1} is not a glyph"
    cell = Image.new("L", (10, 20), 0)
    ImageDraw.Draw(cell).text((0, 0), chr(32 + k), font=font, fill=255)
    lines[first + k] = "{" + ",".join(map(str, cell.tobytes())) + "},"
inc.write_text("\n".join(lines))
