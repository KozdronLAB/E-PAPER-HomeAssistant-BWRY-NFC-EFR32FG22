# SPDX-License-Identifier: GPL-3.0-or-later
"""Numbers: display check-in interval (sent to the controller) and LED pulse duration (HA setting)."""
from __future__ import annotations

from homeassistant.components.number import NumberDeviceClass, NumberEntity, NumberMode
from homeassistant.const import EntityCategory, UnitOfTime
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .const import INTERVAL_MAX, INTERVAL_MIN, PERIOD_MAX
from .entity import NodeEntity, async_setup_node_entities

LED_MS_MIN = 100
LED_MS_MAX = 10000


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities,
                              lambda c, eui: [IntervalNumber(c, eui), LedDurationNumber(c, eui),
                                             RefreshPeriodNumber(c, eui)])


class IntervalNumber(NodeEntity, NumberEntity):
    """Check-in interval: set with bwry22_set_node, the state is the value confirmed by a check-in."""

    _attr_native_min_value = INTERVAL_MIN
    _attr_native_max_value = INTERVAL_MAX
    _attr_native_step = 1
    _attr_mode = NumberMode.BOX
    _attr_device_class = NumberDeviceClass.DURATION
    _attr_native_unit_of_measurement = UnitOfTime.SECONDS
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "interval")

    @property
    def native_value(self) -> int | None:
        try:
            val = int(self.node.get("interval", "0") or 0)
        except ValueError:
            return None
        return val or None

    async def async_set_native_value(self, value: float) -> None:
        interval = int(value)
        await self.coordinator.async_call("set_node", eui=self.eui, interval=interval, image=-1, auto_update=-1)
        self.coordinator.store.update_node(self.eui, interval=interval)


class LedDurationNumber(NodeEntity, NumberEntity):
    """How long the LEDs light up (used by the LED lights and Identify)."""

    _attr_native_min_value = LED_MS_MIN
    _attr_native_max_value = LED_MS_MAX
    _attr_native_step = 100
    _attr_mode = NumberMode.BOX
    _attr_native_unit_of_measurement = UnitOfTime.MILLISECONDS
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "led_duration")

    @property
    def native_value(self) -> int:
        return int(self.coordinator.store.node(self.eui)["led"]["ms"])

    async def async_set_native_value(self, value: float) -> None:
        self.coordinator.store.update_node(self.eui, led={"ms": int(value)})
        self.async_write_ha_state()


class RefreshPeriodNumber(NodeEntity, NumberEntity):
    """Periodic content refresh in minutes (0 = only on demand)."""

    _attr_native_min_value = 0
    _attr_native_max_value = PERIOD_MAX
    _attr_native_step = 1
    _attr_mode = NumberMode.BOX
    _attr_native_unit_of_measurement = UnitOfTime.MINUTES

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "refresh_period")

    @property
    def native_value(self) -> int:
        return int(self.coordinator.store.node(self.eui)["content"].get("period") or 0)

    async def async_set_native_value(self, value: float) -> None:
        self.coordinator.store.update_node(self.eui, content={"period": int(value)})
        self.coordinator.frames.async_schedule(self.eui)
        self.async_write_ha_state()
