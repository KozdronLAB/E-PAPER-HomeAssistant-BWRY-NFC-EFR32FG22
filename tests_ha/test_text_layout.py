# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 5.2: Text layout (3 lines, accent bar, bundled Roboto) - golden previews, Polish characters.

Regenerate the golden PNGs after an intended layout change (or a Pillow/FreeType update that moves pixels):
BWRY22_UPDATE_GOLDEN=1 python -m pytest -q -c tests_ha/pytest.ini -k text_layout  (then look at them).
"""
from __future__ import annotations

import os
from pathlib import Path

from PIL import Image, ImageChops
import pytest

from custom_components.bwry22.content import render_text, text_image

GOLDEN = Path(__file__).parent / "golden"
CASES = {
    "text_red": ("Kuchnia", "Zażółć gęślą", "Łódź 21,5 °C", "jaźń ĄĘŚĆŃ", "red"),
    "text_yellow": ("Salon", "Witaj", "Home Assistant", "", "yellow"),
    "text_black": ("Biuro", "Spotkanie 14:00", "Sala 2", "do 15:30", "black"),
}


@pytest.mark.parametrize("case", list(CASES))
def test_golden_preview(case: str) -> None:
    res = render_text(*CASES[case])
    assert len(res.frame) == 5512 and res.preview.size == (212, 104)
    path = GOLDEN / f"{case}.png"
    if os.environ.get("BWRY22_UPDATE_GOLDEN"):
        res.preview.save(path)
    golden = Image.open(path)
    assert ImageChops.difference(res.preview.convert("RGB"), golden.convert("RGB")).getbbox() is None, case


def test_polish_characters_have_glyphs() -> None:
    """Every Polish letter is drawn differently from its base letter (no missing-glyph boxes)."""
    for pl, base in zip("ąćęłńóśźżĄĆĘŁŃÓŚŹŻ", "acelnoszzACELNOSZZ", strict=True):
        a = text_image("", pl * 3, "", "", "red")
        b = text_image("", base * 3, "", "", "red")
        assert ImageChops.difference(a, b).getbbox() is not None, pl
    assert ImageChops.difference(text_image("", "ź", "", ""), text_image("", "ż", "", "")).getbbox()


def test_only_panel_colours_and_accent() -> None:
    res = render_text("X", "a", "b", "c", "yellow")
    colours = {c for _, c in res.preview.convert("RGB").getcolors(256)}
    assert len(colours) <= 4
    rgb = res.preview.convert("RGB")
    assert rgb.getpixel((100, 5)) == rgb.getpixel((100, 101))  # header bar and bottom stripe in the accent
    assert rgb.getpixel((100, 5)) != (255, 255, 255)
