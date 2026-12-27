# SPDX-License-Identifier: GPL-3.0-or-later
"""Texts: the three lines of the Text layout and the picture URL (Dashboard / Picture)."""
from __future__ import annotations

from homeassistant.components.text import TextEntity, TextMode
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_feature_entities, async_setup_node_entities, has_nfc


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities, lambda c, eui: [
        ContentText(c, eui, "line1", "line1", "text"),
        ContentText(c, eui, "line2", "line2", "text"),
        ContentText(c, eui, "line3", "line3", "text"),
        ContentText(c, eui, "image_url", "url", None),
    ])
    async_setup_feature_entities(entry.runtime_data, async_add_entities, has_nfc,
                                 lambda c, eui: [NfcUrlText(c, eui)])


class ContentText(NodeEntity, TextEntity):
    """Content text kept in the store; a change re-renders when it affects the current source."""

    _attr_native_max = 255
    _attr_mode = TextMode.TEXT

    def __init__(self, coordinator, eui: str, key: str, field: str, source: str | None) -> None:
        super().__init__(coordinator, eui, key)
        self._field = field
        self._source = source  # None = any non-text source (lines and image URL are main controls)

    @property
    def native_value(self) -> str:
        return self.coordinator.store.node(self.eui)["content"].get(self._field, "")

    async def async_set_value(self, value: str) -> None:
        if value == self.native_value:
            return
        self.coordinator.store.update_node(self.eui, content={self._field: value})
        self.async_write_ha_state()
        source = self.coordinator.store.node(self.eui)["content"]["source"]
        if (self._source == "text") == (source == "text"):
            self.coordinator.frames.async_request_refresh(self.eui, manual=True)


class NfcUrlText(NodeEntity, TextEntity):
    """Own URL of the NFC record (used with the "custom URL" record)."""

    _attr_native_max = 170
    _attr_mode = TextMode.TEXT
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "nfc_url")

    @property
    def native_value(self) -> str:
        return self.coordinator.store.node(self.eui)["nfc"].get("url", "")

    async def async_set_value(self, value: str) -> None:
        from .select import async_send_nfc  # noqa: PLC0415

        if int(self.coordinator.store.node(self.eui)["nfc"].get("mode", 0)) == 3:
            try:
                await async_send_nfc(self.coordinator, self.eui, 3, value)
            finally:
                self.async_write_ha_state()
        self.coordinator.store.update_node(self.eui, nfc={"url": value})
        self.async_write_ha_state()
