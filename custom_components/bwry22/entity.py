# SPDX-License-Identifier: GPL-3.0-or-later
"""Base entities: controller (below the ESPHome device) and display (device per EUI)."""
from __future__ import annotations

from collections.abc import Callable

from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.entity import Entity

from .bridge import BridgeCoordinator
from .const import DOMAIN


class Bwry22Entity(Entity):
    """Pushes state on every coordinator change."""

    _attr_has_entity_name = True
    _attr_should_poll = False

    def __init__(self, coordinator: BridgeCoordinator) -> None:
        self.coordinator = coordinator

    async def async_added_to_hass(self) -> None:
        self.async_on_remove(self.coordinator.async_add_listener(self._handle_update))

    def _handle_update(self) -> None:
        self.async_write_ha_state()


class ControllerEntity(Bwry22Entity):
    """Entity of the controller device of this entry (below the ESPHome device)."""

    def __init__(self, coordinator: BridgeCoordinator, key: str) -> None:
        super().__init__(coordinator)
        self._attr_translation_key = key
        self._attr_unique_id = f"{coordinator.entry.unique_id}_{key}"
        self._attr_device_info = DeviceInfo(identifiers={coordinator.controller_identifier})

    @property
    def available(self) -> bool:
        return self.coordinator.available

    def _ctrl(self, field: str) -> str | None:
        return self.coordinator.controller.get(field)


class NodeEntity(Bwry22Entity):
    """Entity of one display (device identifiers {(bwry22, eui)})."""

    def __init__(self, coordinator: BridgeCoordinator, eui: str, key: str) -> None:
        super().__init__(coordinator)
        self.eui = eui
        self._attr_translation_key = key
        self._attr_unique_id = f"{eui}_{key}"
        self._attr_device_info = DeviceInfo(identifiers={(DOMAIN, eui)})

    @property
    def available(self) -> bool:
        return self.coordinator.available and self.eui in self.coordinator.nodes

    @property
    def node(self) -> dict[str, str]:
        return self.coordinator.nodes.get(self.eui, {})


def async_setup_node_entities(coordinator: BridgeCoordinator, async_add_entities: Callable[[list], None],
                              factory: Callable[[BridgeCoordinator, str], list[Entity]]) -> None:
    """Create a platform's entities for every display device, now and when new ones appear."""

    def add(eui: str) -> None:
        if entities := factory(coordinator, eui):
            async_add_entities(entities)

    coordinator.entry.async_on_unload(coordinator.async_add_node_listener(add))


def mv_to_volts(raw: str | None) -> float | None:
    """`batt_mv` (text, 0 = no measurement) -> volts."""
    try:
        mv = int(raw or "0")
    except ValueError:
        return None
    return None if mv <= 0 else round(mv / 1000, 3)


def battery_percent(volts: float | None) -> int | None:
    """Linear 2.4-3.0 V -> 0-100 % (curve of the CR2450 to be measured, ROADMAP)."""
    if volts is None:
        return None
    return round(max(0.0, min(1.0, (volts - 2.4) / 0.6)) * 100)


def fw_text(raw: str | None) -> str | None:
    try:
        fw = int(raw or "0")
    except ValueError:
        return None
    return None if fw <= 0 else f"0x{fw:04x}"


def async_setup_feature_entities(coordinator: BridgeCoordinator, async_add_entities: Callable[[list], None],
                                 supported: Callable[[dict[str, str]], bool],
                                 factory: Callable[[BridgeCoordinator, str], list[Entity]]) -> None:
    """Like async_setup_node_entities, but only once the display reports the feature (e.g. nfc_caps > 0)."""
    waiting: set[str] = set()

    def check(eui: str) -> None:
        if supported(coordinator.nodes.get(eui, {})):
            waiting.discard(eui)
            async_add_entities(factory(coordinator, eui))
        else:
            waiting.add(eui)

    def on_update() -> None:
        for eui in list(waiting):
            if eui not in coordinator.nodes and coordinator.synced:
                continue
            check(eui)

    coordinator.entry.async_on_unload(coordinator.async_add_node_listener(check))
    coordinator.entry.async_on_unload(coordinator.async_add_listener(on_update))


def has_nfc(node: dict[str, str]) -> bool:
    try:
        return int(node.get("nfc_caps", "0") or 0) > 0
    except ValueError:
        return False


def has_tap(node: dict[str, str]) -> bool:
    """Firmware 0x0008+ reports taps (tap_unsupported below)."""
    try:
        return int(node.get("fw", "0") or 0) >= 8
    except ValueError:
        return False
