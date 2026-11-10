#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Render the transparent standby overlay displayd composites over the page.

The panel frame displayd presents is opaque xrgb8888, so a standby *image*
replaces whatever was on screen. This overlay is the alternative: a full-panel
RGBA buffer that is transparent everywhere except a small marker, which
displayd alpha-blends over its canonical frame. The page therefore stays
readable while the screen is parked.

The output is raw RGBA8888, row-major, no header - exactly width*height*4
bytes - because displayd reads it with a single sized read and refuses
anything else.
"""

from __future__ import annotations

import argparse
import pathlib
import sys

try:
    from PIL import Image, ImageDraw, ImageFilter, ImageFont
except ImportError:  # pragma: no cover - dependency is documented in the usage
    sys.exit("Pillow is required: pip install pillow")

# DejaVu Sans is hinted well enough to stay crisp on e-ink at small sizes and
# ships with the toolchain image, so the asset is reproducible on any builder.
DEFAULT_FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"


def render(width: int, height: int, text: str, font_path: str, size: int,
           margin_x: int, margin_y: int, tracking: int, halo: bool) -> Image.Image:
    overlay = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    font = ImageFont.truetype(font_path, size)

    # Letter-spacing has to be applied by hand: PIL draws a run at once.
    glyphs = []
    total = 0
    for index, character in enumerate(text):
        box = font.getbbox(character)
        advance = font.getlength(character)
        glyphs.append((character, advance, box))
        total += advance + (tracking if index + 1 < len(text) else 0)

    ascent, _ = font.getmetrics()
    origin_x = width - margin_x - total
    origin_y = margin_y

    def draw_text(target: Image.Image, fill) -> None:
        pen = ImageDraw.Draw(target)
        x = origin_x
        for character, advance, _ in glyphs:
            pen.text((x, origin_y), character, font=font, fill=fill)
            x += advance + tracking

    # Build the glyph coverage as an alpha mask. Blurring a colour image that
    # is transparent elsewhere would pull the transparent pixels' black into
    # the halo and leave a grey smudge, so only the mask is ever blurred.
    mask = Image.new("L", overlay.size, 0)
    draw_text(mask, 255)

    if halo:
        # A soft white halo keeps the marker legible where the page underneath
        # is dark. It is invisible over a white page and paints no box.
        glow_alpha = mask.filter(ImageFilter.GaussianBlur(7))
        glow_alpha = glow_alpha.point(lambda value: min(255, int(value * 2.4)))
        white = Image.new("L", overlay.size, 255)
        glow = Image.merge("RGBA", (white, white, white, glow_alpha))
        overlay = Image.alpha_composite(overlay, glow)

    ink_rgb = Image.new("L", overlay.size, 26)
    ink = Image.merge("RGBA", (ink_rgb, ink_rgb, ink_rgb, mask))
    overlay = Image.alpha_composite(overlay, ink)

    _ = ascent  # kept for readability of the baseline maths above
    return overlay


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--width", required=True, type=int)
    parser.add_argument("--height", required=True, type=int)
    parser.add_argument("--preview", type=pathlib.Path,
                        help="also write a PNG for eyeballing the result")
    parser.add_argument("--text", default="standby")
    parser.add_argument("--font", default=DEFAULT_FONT)
    parser.add_argument("--size", type=int, default=44)
    parser.add_argument("--margin-x", type=int, default=56)
    parser.add_argument("--margin-y", type=int, default=44)
    parser.add_argument("--tracking", type=int, default=3,
                        help="extra pixels between glyphs")
    parser.add_argument("--no-halo", action="store_true")
    options = parser.parse_args()

    if options.width <= 0 or options.height <= 0:
        sys.exit("panel width and height must be positive")

    if not pathlib.Path(options.font).is_file():
        sys.exit(f"font not found: {options.font}")

    overlay = render(options.width, options.height, options.text, options.font, options.size,
                     options.margin_x, options.margin_y, options.tracking,
                     not options.no_halo)

    payload = overlay.tobytes()
    expected = options.width * options.height * 4
    if len(payload) != expected:
        sys.exit(f"internal error: produced {len(payload)} bytes, expected {expected}")

    options.output.parent.mkdir(parents=True, exist_ok=True)
    options.output.write_bytes(payload)
    if options.preview:
        options.preview.parent.mkdir(parents=True, exist_ok=True)
        # Flatten onto white so the preview shows what a blank page would look
        # like; the shipped asset keeps its alpha.
        backdrop = Image.new("RGBA", overlay.size, (255, 255, 255, 255))
        Image.alpha_composite(backdrop, overlay).convert("RGB").save(options.preview)
    print(f"wrote {options.output} ({len(payload)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
