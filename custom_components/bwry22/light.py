# SPDX-License-Identifier: GPL-3.0-or-later
"""Lights: the display's RGB LED and white LED as a pulse (sent at the next check-in, off after the duration)."""
from __future__ import annotations

from typing import Any

from homeassistant.components.light import ATTR_RGB_COLOR, ColorMode, LightEntity
from homeassistant.core import CALLBACK_TYPE, HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback
from homeassistant.helpers.event import async_call_later

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_node_entities

LED_R, LED_G, LED_B, LED_W = 1, 2, 4, 8


def rgb_to_mask(rgb: tuple[int, int, int]) -> int:
    """Nearest R/G/B combination: channels at >= half of the strongest one (and >= 64) light up."""
    peak = max(rgb)
    if peak == 0:
        return LED_R | LED_G | LED_B
    limit = max(peak / 2, 64)
    mask = 0
    for bit, val in zip((LED_R, LED_G, LED_B), rgb, strict=True):
        if val >= limit:
            mask |= bit
    return mask or (LED_R, LED_G, LED_B)[rgb.index(peak)]


def mask_to_rgb(mask: int) -> tuple[int, int, int]:
    return (255 if mask & LED_R else 0, 255 if mask & LED_G else 0, 255 if mask & LED_B else 0)


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities,
                              lambda c, eui: [LedLight(c, eui, "led_rgb"), LedLight(c, eui, "led_white")])


class LedLight(NodeEntity, LightEntity):
    """On = a pulse was queued and its duration has not passed yet."""

    def __init__(self, coordinator, eui: str, key: str) -> None:
        super().__init__(coordinator, eui, key)
        self._rgb = key == "led_rgb"
        self._attr_color_mode = ColorMode.RGB if self._rgb else ColorMode.ONOFF
        self._attr_supported_color_modes = {self._attr_color_mode}
        self._attr_is_on = False
        self._attr_rgb_color = (255, 255, 255) if self._rgb else None
        self._off_timer: CALLBACK_TYPE | None = None

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self.async_on_remove(self._cancel)

    @callback
    def _cancel(self) -> None:
        if self._off_timer is not None:
            self._off_timer()
            self._off_timer = None

    async def async_turn_on(self, **kwargs: Any) -> None:
        if self._rgb:
            mask = rgb_to_mask(tuple(kwargs.get(ATTR_RGB_COLOR, self._attr_rgb_color)))
        else:
            mask = LED_W
        ms = int(self.coordinator.store.node(self.eui)["led"]["ms"])
        await self.coordinator.async_call("led", eui=self.eui, mask=mask, ms=ms)
        if self._rgb:
            self._attr_rgb_color = mask_to_rgb(mask)
        self._attr_is_on = True
        self._cancel()
        self._off_timer = async_call_later(self.hass, ms / 1000, self._pulse_over)
        self.async_write_ha_state()

    async def async_turn_off(self, **kwargs: Any) -> None:
        await self.coordinator.async_call("led", eui=self.eui, mask=0, ms=0)  # cancels a pending pulse
        self._cancel()
        self._attr_is_on = False
        self.async_write_ha_state()

    @callback
    def _pulse_over(self, _now: Any) -> None:
        self._off_timer = None
        self._attr_is_on = False
        self.async_write_ha_state()
