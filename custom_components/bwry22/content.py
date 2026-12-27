# SPDX-License-Identifier: GPL-3.0-or-later
"""Content rendered in HA: the "Text" layout (same layout as the controller's built-in slot layout).

Header bar in the accent colour with the display name, line 1 big, lines 2/3 small, accent stripe at the bottom
(components/bwry22/bwry22_display.cpp). Fonts: Roboto Bold/Medium (OFL-1.1, fonts/OFL.txt), drawn without
anti-aliasing so the frame keeps the 4 panel colours. Visual, not byte, compatibility with the controller.
Blocking (Pillow): call from an executor.
"""
from __future__ import annotations

from functools import cache
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

from .render import H, W, Result, convert

FONTS = Path(__file__).parent / "fonts"
ACCENTS: dict[str, tuple[int, int, int]] = {"red": (255, 0, 0), "yellow": (255, 255, 0), "black": (0, 0, 0)}
WHITE, BLACK = (255, 255, 255), (0, 0, 0)


@cache
def _font(name: str, size: int) -> ImageFont.FreeTypeFont:
    return ImageFont.truetype(str(FONTS / name), size)


def text_image(name: str, line1: str, line2: str, line3: str, accent: str = "red") -> Image.Image:
    """212 x 104 RGB picture of the Text layout."""
    acc = ACCENTS.get(accent, ACCENTS["red"])
    on_acc = BLACK if accent == "yellow" else WHITE
    im = Image.new("RGB", (W, H), WHITE)
    d = ImageDraw.Draw(im)
    d.fontmode = "1"  # no anti-aliasing: only panel colours
    d.rectangle((0, 0, W - 1, 21), fill=acc)
    d.text((4, 11), name or "", font=_font("Roboto-Bold.ttf", 15), fill=on_acc, anchor="lm")
    d.text((4, 38), line1 or "", font=_font("Roboto-Bold.ttf", 22), fill=BLACK, anchor="lm")
    small = _font("Roboto-Medium.ttf", 15)
    d.text((4, 63), line2 or "", font=small, fill=BLACK, anchor="lm")
    d.text((4, 84), line3 or "", font=small, fill=BLACK, anchor="lm")
    d.rectangle((0, 99, W - 1, H - 1), fill=acc)
    return im


def render_text(name: str, line1: str, line2: str, line3: str, accent: str = "red") -> Result:
    """Text layout -> panel frame (5512 B) + preview + CRC."""
    return convert(text_image(name, line1, line2, line3, accent), fit="fill", dither="none")
