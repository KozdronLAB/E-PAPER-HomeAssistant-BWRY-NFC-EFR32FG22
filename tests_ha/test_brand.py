# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 9.3: brand images in custom_components/bwry22/brand/ meet the Home Assistant brands rules.

Rules (home-assistant/brands README): PNG, icon 1:1 = 256x256 (icon@2x 512x512), logo: shortest side 128-256 px
(logo@2x 256-512), trimmed (no empty transparent border), transparent background allowed, dark_* variants optional.
HA 2026.10 serves these files for custom integrations (homeassistant/components/brands).
"""
from __future__ import annotations

from pathlib import Path

from PIL import Image

BRAND = Path(__file__).resolve().parents[1] / "custom_components" / "bwry22" / "brand"


def _open(name: str) -> Image.Image:
    im = Image.open(BRAND / name)
    assert im.format == "PNG", name
    return im


def test_icons_square() -> None:
    for name, size in (("icon.png", 256), ("icon@2x.png", 512)):
        im = _open(name)
        assert im.size == (size, size), (name, im.size)
        assert im.getbbox() is not None


def test_logos_size_and_trimmed() -> None:
    for name, lo, hi in (("logo.png", 128, 256), ("logo@2x.png", 256, 512), ("dark_logo.png", 128, 256),
                         ("dark_logo@2x.png", 256, 512)):
        im = _open(name).convert("RGBA")
        assert lo <= min(im.size) <= hi, (name, im.size)
        assert im.getchannel("A").getbbox() == (0, 0, *im.size), f"{name} not trimmed"


def test_only_known_names() -> None:
    allowed = {"icon.png", "icon@2x.png", "logo.png", "logo@2x.png", "dark_icon.png", "dark_icon@2x.png",
               "dark_logo.png", "dark_logo@2x.png"}
    assert {p.name for p in BRAND.iterdir()} <= allowed


async def test_home_assistant_serves_the_icon(hass, hass_client) -> None:
    """HA's brands component serves our files (no CDN fallback needed for the integration icon)."""
    from homeassistant.setup import async_setup_component  # noqa: PLC0415

    assert await async_setup_component(hass, "brands", {})
    client = await hass_client()
    resp = await client.get("/api/brands/integration/bwry22/icon.png")
    assert resp.status == 200
    assert await resp.read() == (BRAND / "icon.png").read_bytes()
