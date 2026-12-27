# SPDX-License-Identifier: GPL-3.0-or-later
"""Selects: content source and accent colour of a display."""
from __future__ import annotations

from homeassistant.components.select import SelectEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .content import ACCENTS
from .bridge import BridgeError
from .entity import NodeEntity, async_setup_feature_entities, async_setup_node_entities, has_nfc

NFC_MODES = ["keep", "ha_tag", "ha_tag_state", "custom_url"]  # index = `mode` of bwry22_set_nfc
from .frames import SOURCES


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities, lambda c, eui: [
        ContentSelect(c, eui, "content_source", "source", list(SOURCES)),
        ContentSelect(c, eui, "accent", "accent", list(ACCENTS)),
    ])
    async_setup_feature_entities(entry.runtime_data, async_add_entities, has_nfc,
                                 lambda c, eui: [NfcRecordSelect(c, eui)])


class ContentSelect(NodeEntity, SelectEntity):
    """A content setting kept in the store; a change re-renders the display.

    The content source is a main control (next to the text lines and Refresh now); the accent colour is a setting.
    """

    def __init__(self, coordinator, eui: str, key: str, field: str, options: list[str]) -> None:
        super().__init__(coordinator, eui, key)
        self._field = field
        self._attr_options = options
        if key != "content_source":
            self._attr_entity_category = EntityCategory.CONFIG

    @property
    def current_option(self) -> str | None:
        return self.coordinator.store.node(self.eui)["content"].get(self._field)

    async def async_select_option(self, option: str) -> None:
        if option == self.current_option:
            return
        self.coordinator.store.update_node(self.eui, content={self._field: option})
        self.async_write_ha_state()
        self.coordinator.frames.async_request_refresh(self.eui, manual=True)


async def async_send_nfc(coordinator, eui: str, mode: int, url: str) -> None:
    """bwry22_set_nfc; the status follows the confirmation or the error (nfc_size -> too_large)."""
    try:
        await coordinator.async_call("set_nfc", eui=eui, mode=mode, url=url if mode == 3 else "", state="",
                                     min_interval=0)
    except BridgeError as err:
        coordinator.nfc_status[eui] = "too_large" if err.reason == "nfc_size" else err.reason
        coordinator.async_notify()
        raise
    coordinator.nfc_status[eui] = "queued"
    coordinator.async_notify()


class NfcRecordSelect(NodeEntity, SelectEntity):
    """What the display writes to its NFC tag (bwry22_set_nfc `mode`)."""

    _attr_entity_category = EntityCategory.CONFIG
    _attr_options = NFC_MODES

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "nfc_record")

    @property
    def current_option(self) -> str:
        return NFC_MODES[int(self.coordinator.store.node(self.eui)["nfc"].get("mode", 0))]

    async def async_select_option(self, option: str) -> None:
        mode = NFC_MODES.index(option)
        url = self.coordinator.store.node(self.eui)["nfc"].get("url", "")
        try:
            await async_send_nfc(self.coordinator, self.eui, mode, url)
        finally:
            self.async_write_ha_state()  # on an error the previous option stays
        self.coordinator.store.update_node(self.eui, nfc={"mode": mode})
        self.async_write_ha_state()
