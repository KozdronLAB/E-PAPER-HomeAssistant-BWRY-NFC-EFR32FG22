# SPDX-License-Identifier: GPL-3.0-or-later
"""Buttons: identify a display (white LED flash at the next check-in)."""
from __future__ import annotations

from homeassistant.components.button import ButtonDeviceClass, ButtonEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_node_entities

LED_WHITE = 8


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities, lambda c, eui: [IdentifyButton(c, eui), RefreshButton(c, eui)])


class IdentifyButton(NodeEntity, ButtonEntity):
    _attr_device_class = ButtonDeviceClass.IDENTIFY
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "identify")

    async def async_press(self) -> None:
        ms = int(self.coordinator.store.node(self.eui)["led"]["ms"])
        await self.coordinator.async_call("led", eui=self.eui, mask=LED_WHITE, ms=ms)


class RefreshButton(NodeEntity, ButtonEntity):
    """Render the content now and send it (before periodic refreshes)."""

    _attr_icon = "mdi:refresh"

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "refresh")

    async def async_press(self) -> None:
        self.coordinator.frames.async_request_refresh(self.eui, manual=True)
