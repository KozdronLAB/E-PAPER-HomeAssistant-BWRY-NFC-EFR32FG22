# SPDX-License-Identifier: GPL-3.0-or-later
"""Switches: display tap reporting (pairing mode is the native switch of the controller's ESPHome device)."""
from __future__ import annotations

from typing import Any

from homeassistant.components.switch import SwitchEntity
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_feature_entities, has_tap


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_feature_entities(entry.runtime_data, async_add_entities, has_tap,
                                 lambda c, eui: [TapSwitch(c, eui)])


class TapSwitch(NodeEntity, SwitchEntity):
    """Tap reporting (bwry22_set_tap); state from the table flags (bit 1)."""

    _attr_icon = "mdi:gesture-tap"

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "tap_reporting")

    @property
    def is_on(self) -> bool | None:
        flags = self.node.get("flags")
        if flags is None:
            stored = self.coordinator.store.node(self.eui)["tap"]
            return None if stored is None else bool(stored)
        return bool(int(flags) & 2)

    async def _set(self, on: bool) -> None:
        await self.coordinator.async_call("set_tap", eui=self.eui, enable=int(on), feedback=-1)
        self.coordinator.store.update_node(self.eui, tap=on)
        node = self.coordinator.nodes.get(self.eui)
        if node is not None:
            flags = int(node.get("flags", "0") or 0)
            node["flags"] = str(flags | 2 if on else flags & ~2)
        self.async_write_ha_state()

    async def async_turn_on(self, **kwargs: Any) -> None:
        await self._set(True)

    async def async_turn_off(self, **kwargs: Any) -> None:
        await self._set(False)
