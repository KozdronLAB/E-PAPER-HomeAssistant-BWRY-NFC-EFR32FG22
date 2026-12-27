# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 1.1 / public-release-sales 1.5: manifest.json and hacs.json carry the keys hassfest and the Marketplace need."""
from __future__ import annotations

import json
from pathlib import Path

from homeassistant.loader import async_get_custom_components

ROOT = Path(__file__).resolve().parents[1]
INTEGRATION = ROOT / "custom_components" / "bwry22"


def test_manifest_keys() -> None:
    m = json.loads((INTEGRATION / "manifest.json").read_text())
    for key in ("domain", "name", "codeowners", "config_flow", "dependencies", "documentation", "integration_type",
                "iot_class", "issue_tracker", "requirements", "version"):
        assert key in m, key
    assert m["domain"] == "bwry22"
    assert m["config_flow"] is True
    assert m["integration_type"] == "hub"
    assert m["iot_class"] == "local_push"
    assert "esphome" in m["dependencies"]
    assert m["documentation"].startswith("https://") and m["issue_tracker"].startswith("https://")
    repo = "https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22"
    assert m["documentation"] == repo and m["issue_tracker"] == f"{repo}/issues"
    assert m["codeowners"] == ["@KozdronLAB"] and m["name"] == "BWRY 2.2 HA"
    assert m["version"] == "1.0.0"  # = the release tag v1.0.0 (Marketplace refuses an install without it)
    parts = m["version"].split(".")
    assert len(parts) == 3 and all(p.isdigit() for p in parts)
    # hassfest: keys after domain/name sorted
    keys = list(m)
    assert keys[:2] == ["domain", "name"] and keys[2:] == sorted(keys[2:])


def test_hacs_json() -> None:
    h = json.loads((ROOT / "hacs.json").read_text())
    assert h["name"] == "BWRY 2.2 HA"
    assert h["render_readme"] is True
    major, minor, *_ = (int(x) for x in h["homeassistant"].split("."))
    assert (major, minor) >= (2026, 10)
    assert "zip_release" not in h


async def test_integration_is_loadable(hass) -> None:
    comps = await async_get_custom_components(hass)
    assert "bwry22" in comps
    assert comps["bwry22"].config_flow is True
