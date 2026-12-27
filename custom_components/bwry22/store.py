# SPDX-License-Identifier: GPL-3.0-or-later
"""Per-entry storage: display names and settings, ignored EUIs, slot export, last frame (preview).

The controller table stays the source of truth for membership and radio data; this store only keeps what HA
decides (names, content, interval, LED, NFC, tap) so it survives restarts and reloads.
"""
from __future__ import annotations

import base64
import copy
from typing import Any

from homeassistant.core import HomeAssistant
from homeassistant.helpers.storage import Store

from .const import STORAGE_KEY, STORAGE_VERSION

SAVE_DELAY = 2.0

NODE_DEFAULTS: dict[str, Any] = {
    "name": None,  # None = name derived from the EUI
    "interval": None,  # seconds; None = keep the controller's value
    "content": {"source": "text", "line1": "", "line2": "", "line3": "", "accent": "red", "url": "", "period": 0},
    "led": {"ms": 2000},
    "nfc": {"mode": 0, "url": ""},
    "tap": None,  # None = not decided yet (enabled after adoption when the firmware supports taps)
    "auto_update": False,
    "origin_slot": 0,
}


def _empty() -> dict[str, Any]:
    return {"nodes": {}, "ignored": [], "slot_export": {}, "frames": {}}


class Bwry22Store:
    """Versioned store of one config entry."""

    def __init__(self, hass: HomeAssistant, entry_id: str) -> None:
        self._store: Store[dict[str, Any]] = Store(hass, STORAGE_VERSION, STORAGE_KEY.format(entry_id))
        self.data: dict[str, Any] = _empty()

    async def async_load(self) -> None:
        loaded = await self._store.async_load()
        self.data = _empty()
        if loaded:
            self.data.update(loaded)

    def _save(self) -> None:
        self._store.async_delay_save(lambda: self.data, SAVE_DELAY)

    async def async_flush(self) -> None:
        await self._store.async_save(self.data)

    async def async_remove(self) -> None:
        await self._store.async_remove()

    # ------------------------------------------------------------ nodes
    def node(self, eui: str) -> dict[str, Any]:
        """Settings of a display (defaults merged in; a copy - change with update_node)."""
        merged = copy.deepcopy(NODE_DEFAULTS)
        for key, val in self.data["nodes"].get(eui, {}).items():
            if isinstance(val, dict) and isinstance(merged.get(key), dict):
                merged[key].update(val)
            else:
                merged[key] = val
        return merged

    def has_node(self, eui: str) -> bool:
        return eui in self.data["nodes"]

    def update_node(self, eui: str, **changes: Any) -> None:
        node = self.data["nodes"].setdefault(eui, {})
        for key, val in changes.items():
            if isinstance(val, dict):
                node.setdefault(key, {}).update(val)
            else:
                node[key] = val
        self._save()

    def remove_node(self, eui: str) -> None:
        self.data["nodes"].pop(eui, None)
        self.data["frames"].pop(eui, None)
        self._save()

    # ------------------------------------------------------------ ignored EUIs, slot export
    @property
    def ignored(self) -> list[str]:
        return list(self.data["ignored"])

    def set_ignored(self, eui: str, ignored: bool) -> None:
        lst = self.data["ignored"]
        if ignored and eui not in lst:
            lst.append(eui)
        elif not ignored and eui in lst:
            lst.remove(eui)
        self._save()

    @property
    def slot_export(self) -> dict[str, dict[str, str]]:
        """Saved slot-mode settings keyed by slot number (as text)."""
        return self.data["slot_export"]

    def set_slot_export(self, slots: dict[str, dict[str, str]]) -> None:
        self.data["slot_export"] = slots
        self._save()

    # ------------------------------------------------------------ last frame (preview)
    def set_frame(self, eui: str, crc: str, frame: bytes, png: bytes | None = None) -> None:
        self.data["frames"][eui] = {"crc": crc, "frame": base64.b64encode(frame).decode(),
                                    "png": base64.b64encode(png).decode() if png else None}
        self._save()

    def frame(self, eui: str) -> tuple[str, bytes, bytes | None] | None:
        f = self.data["frames"].get(eui)
        if not f:
            return None
        return f["crc"], base64.b64decode(f["frame"]), base64.b64decode(f["png"]) if f.get("png") else None
