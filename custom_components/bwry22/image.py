# SPDX-License-Identifier: GPL-3.0-or-later
"""Image: screen preview - the last frame a check-in confirmed (in the 4 panel colours, 212 x 104)."""
from __future__ import annotations

from homeassistant.components.image import ImageEntity
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback
from homeassistant.util import dt as dt_util

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_node_entities


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities,
                              lambda c, eui: [ScreenPreview(hass, c, eui)])


class ScreenPreview(NodeEntity, ImageEntity):
    _attr_content_type = "image/png"

    def __init__(self, hass: HomeAssistant, coordinator, eui: str) -> None:
        NodeEntity.__init__(self, coordinator, eui, "screen_preview")
        ImageEntity.__init__(self, hass)
        self._shown_crc: str | None = None
        self._png: bytes | None = None
        self._check()

    def _check(self) -> None:
        stored = self.coordinator.store.frame(self.eui)
        crc = self.node.get("crc")
        if stored is not None and crc == stored[0] and crc != self._shown_crc and stored[2]:
            self._shown_crc = crc
            self._png = stored[2]
            self._attr_image_last_updated = dt_util.utcnow()

    def _handle_update(self) -> None:
        self._check()
        super()._handle_update()

    async def async_image(self) -> bytes | None:
        return self._png
