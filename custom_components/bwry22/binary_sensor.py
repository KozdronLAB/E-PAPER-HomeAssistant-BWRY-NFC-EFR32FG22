# SPDX-License-Identifier: GPL-3.0-or-later
"""Binary sensors: controller table full, connection to the bridge; display screen current and connection."""
from __future__ import annotations

import time
from typing import Any

from homeassistant.components.binary_sensor import BinarySensorDeviceClass, BinarySensorEntity
from homeassistant.const import EntityCategory
from homeassistant.core import CALLBACK_TYPE, HomeAssistant, callback
from homeassistant.helpers.event import async_call_later
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .entity import ControllerEntity, NodeEntity, async_setup_node_entities

CONNECTION_FACTOR = 2.5  # x interval
CONNECTION_MIN_S = 180.0


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    coord = entry.runtime_data
    async_add_entities([BridgeConnectionSensor(coord)])
    async_setup_node_entities(coord, async_add_entities,
                              lambda c, eui: [ScreenCurrentSensor(c, eui), NodeConnectionSensor(c, eui)])


class BridgeConnectionSensor(ControllerEntity, BinarySensorEntity):
    """Connected and synchronised with the bridge (events arrive)."""

    _attr_device_class = BinarySensorDeviceClass.CONNECTIVITY
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "bridge_connection")

    @property
    def available(self) -> bool:
        return True

    @property
    def is_on(self) -> bool:
        return self.coordinator.available


class ScreenCurrentSensor(NodeEntity, BinarySensorEntity):
    """CRC reported by the display == CRC of the frame HA sent last (unknown before the first frame)."""

    _attr_icon = "mdi:monitor-shimmer"

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "screen_current")

    @property
    def is_on(self) -> bool | None:
        expected = self.coordinator.expected_crc.get(self.eui)
        if expected is None:
            return None
        return self.node.get("crc") == expected


class NodeConnectionSensor(NodeEntity, BinarySensorEntity):
    """Display heard within 2.5 x its interval (at least 3 min)."""

    _attr_device_class = BinarySensorDeviceClass.CONNECTIVITY
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "connection")
        self._timer: CALLBACK_TYPE | None = None

    def _deadline(self) -> float | None:
        last = self.coordinator.last_checkin.get(self.eui)
        if last is None:
            return None
        try:
            interval = int(self.node.get("interval", "0") or 0)
        except ValueError:
            interval = 0
        return last + max(CONNECTION_FACTOR * interval, CONNECTION_MIN_S)

    @property
    def is_on(self) -> bool:
        deadline = self._deadline()
        return deadline is not None and time.time() <= deadline

    def _handle_update(self) -> None:
        self._schedule()
        super()._handle_update()

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self._schedule()
        self.async_on_remove(self._cancel)

    @callback
    def _cancel(self) -> None:
        if self._timer is not None:
            self._timer()
            self._timer = None

    @callback
    def _schedule(self) -> None:
        self._cancel()
        deadline = self._deadline()
        if deadline is not None and deadline >= time.time():
            self._timer = async_call_later(self.hass, deadline - time.time() + 0.5, self._expired)

    @callback
    def _expired(self, _now: Any) -> None:
        self._timer = None
        self.async_write_ha_state()
