# SPDX-License-Identifier: GPL-3.0-or-later
"""Event: phone tapped on the display's NFC tag (`tap` / `tap_late`)."""
from __future__ import annotations

from homeassistant.components.event import EventEntity
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_feature_entities, has_tap

TAP_KINDS = ["tap", "tap_late"]


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_feature_entities(entry.runtime_data, async_add_entities, has_tap,
                                 lambda c, eui: [TapEvent(c, eui)])


class TapEvent(NodeEntity, EventEntity):
    _attr_event_types = TAP_KINDS
    _attr_icon = "mdi:cellphone-nfc"

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "nfc_tap")

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self.async_on_remove(self.coordinator.async_add_event_listener(self._on_event))

    @callback
    def _on_event(self, name: str, eui: str, data: dict[str, str]) -> None:
        if name != "tap" or eui != self.eui:
            return
        kind = data.get("kind", "tap")
        self._trigger_event(kind if kind in TAP_KINDS else "tap", {"count": data.get("count", "")})
        self.async_write_ha_state()
