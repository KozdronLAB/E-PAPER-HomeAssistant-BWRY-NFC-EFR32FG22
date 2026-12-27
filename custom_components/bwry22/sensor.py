# SPDX-License-Identifier: GPL-3.0-or-later
"""Sensors: controller table and buffers; display battery, radio, temperature, last contact, firmware."""
from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass
from datetime import datetime

from homeassistant.components.sensor import (
    SensorDeviceClass,
    SensorEntity,
    SensorEntityDescription,
    SensorStateClass,
)
from homeassistant.const import (
    PERCENTAGE,
    SIGNAL_STRENGTH_DECIBELS_MILLIWATT,
    EntityCategory,
    UnitOfElectricPotential,
    UnitOfTemperature,
)
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback
from homeassistant.util import dt as dt_util

from . import Bwry22ConfigEntry
from .bridge import BridgeCoordinator
from .entity import (
    ControllerEntity,
    NodeEntity,
    async_setup_feature_entities,
    async_setup_node_entities,
    has_nfc,
    battery_percent,
    fw_text,
    mv_to_volts,
)

# key -> (sync_done field, diagnostic, enabled by default). Only what the controller's ESPHome device does not show
# itself: its native bridge entities (Nodes, Frame buffers used, Events dropped, Node firmware release, Table full,
# Pairing mode) are not duplicated here (public-release-sales decision 4, REMOVED_CONTROLLER_KEYS).
CONTROLLER_SENSORS: dict[str, tuple[str, bool, bool]] = {
    "max_displays": ("max_nodes", True, True),
    "buffers": ("buffers", True, True),
}


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    coord = entry.runtime_data
    async_add_entities(ControllerSensor(coord, key) for key in CONTROLLER_SENSORS)
    async_setup_node_entities(coord, async_add_entities,
                              lambda c, eui: [*(NodeSensor(c, eui, d) for d in NODE_SENSORS),
                                              ContentStatusSensor(c, eui)])
    async_setup_feature_entities(coord, async_add_entities, has_nfc, lambda c, eui: [NfcStatusSensor(c, eui)])


class ControllerSensor(ControllerEntity, SensorEntity):
    """Numeric field of the last `sync_done` (kept current by adopted/removed)."""

    def __init__(self, coordinator, key: str) -> None:
        super().__init__(coordinator, key)
        self._field, diag, enabled = CONTROLLER_SENSORS[key]
        if diag:
            self._attr_entity_category = EntityCategory.DIAGNOSTIC
        self._attr_entity_registry_enabled_default = enabled
        self._attr_state_class = SensorStateClass.MEASUREMENT

    @property
    def native_value(self) -> int | None:
        raw = self._ctrl(self._field)
        if raw in (None, ""):
            return None
        return int(raw)


def _temp(c: BridgeCoordinator, eui: str) -> float | None:
    raw = c.nodes.get(eui, {}).get("temp_c", "")
    try:
        return float(raw) if raw != "" else None
    except ValueError:
        return None


def _int(field: str) -> Callable[[BridgeCoordinator, str], int | None]:
    def get(c: BridgeCoordinator, eui: str) -> int | None:
        raw = c.nodes.get(eui, {}).get(field, "")
        try:
            return int(raw)
        except ValueError:
            return None

    return get


def _rssi(c: BridgeCoordinator, eui: str) -> int | None:
    # 0 before the first checkin (node from sync)
    val = _int("rssi")(c, eui)
    return None if not val else val


def _last_contact(c: BridgeCoordinator, eui: str) -> datetime | None:
    ts = c.last_checkin.get(eui)
    return None if ts is None else dt_util.utc_from_timestamp(int(ts))


@dataclass(frozen=True, kw_only=True)
class NodeSensorDescription(SensorEntityDescription):
    value: Callable[[BridgeCoordinator, str], object]


NODE_SENSORS: tuple[NodeSensorDescription, ...] = (
    NodeSensorDescription(
        key="battery_voltage", device_class=SensorDeviceClass.VOLTAGE,
        native_unit_of_measurement=UnitOfElectricPotential.VOLT, state_class=SensorStateClass.MEASUREMENT,
        suggested_display_precision=2, entity_category=EntityCategory.DIAGNOSTIC,
        value=lambda c, eui: mv_to_volts(c.nodes.get(eui, {}).get("batt_mv"))),
    NodeSensorDescription(
        key="battery", device_class=SensorDeviceClass.BATTERY, native_unit_of_measurement=PERCENTAGE,
        state_class=SensorStateClass.MEASUREMENT,
        value=lambda c, eui: battery_percent(mv_to_volts(c.nodes.get(eui, {}).get("batt_mv")))),
    NodeSensorDescription(
        key="rssi", device_class=SensorDeviceClass.SIGNAL_STRENGTH,
        native_unit_of_measurement=SIGNAL_STRENGTH_DECIBELS_MILLIWATT, state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC, value=_rssi),
    NodeSensorDescription(
        key="temperature", device_class=SensorDeviceClass.TEMPERATURE,
        native_unit_of_measurement=UnitOfTemperature.CELSIUS, state_class=SensorStateClass.MEASUREMENT,
        suggested_display_precision=1, value=_temp),
    NodeSensorDescription(
        key="last_contact", device_class=SensorDeviceClass.TIMESTAMP, entity_category=EntityCategory.DIAGNOSTIC,
        value=_last_contact),
    NodeSensorDescription(
        key="checkins", state_class=SensorStateClass.TOTAL_INCREASING, entity_category=EntityCategory.DIAGNOSTIC,
        entity_registry_enabled_default=False, value=lambda c, eui: c.checkins.get(eui, 0)),
    NodeSensorDescription(
        key="firmware", entity_category=EntityCategory.DIAGNOSTIC, entity_registry_enabled_default=False,
        value=lambda c, eui: fw_text(c.nodes.get(eui, {}).get("fw"))),
    NodeSensorDescription(
        key="lqi", state_class=SensorStateClass.MEASUREMENT, entity_category=EntityCategory.DIAGNOSTIC,
        entity_registry_enabled_default=False, value=_int("lqi")),
)


class NodeSensor(NodeEntity, SensorEntity):
    """Value from the display's last `checkin`/`node`; unknown when not measured."""

    entity_description: NodeSensorDescription

    def __init__(self, coordinator: BridgeCoordinator, eui: str, description: NodeSensorDescription) -> None:
        super().__init__(coordinator, eui, description.key)
        self.entity_description = description

    @property
    def native_value(self):
        return self.entity_description.value(self.coordinator, self.eui)


CONTENT_STATUSES = ["idle", "rendering", "queued", "sending", "sent", "unchanged", "pool_full", "no_url", "bad_url",
                    "timeout", "too_large", "http_error", "network", "bad_image", "error"]


class ContentStatusSensor(NodeEntity, SensorEntity):
    """Last step of the content pipeline (render / download / send) or its error code."""

    _attr_device_class = SensorDeviceClass.ENUM
    _attr_options = CONTENT_STATUSES

    def __init__(self, coordinator: BridgeCoordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "content_status")

    @property
    def native_value(self) -> str:
        status = self.coordinator.frames.status.get(self.eui, "idle")
        return status if status in CONTENT_STATUSES else "error"

    @property
    def extra_state_attributes(self) -> dict[str, str]:
        status = self.coordinator.frames.status.get(self.eui, "idle")
        return {} if status in CONTENT_STATUSES else {"reason": status}


NFC_STATUSES = ["idle", "queued", "written", "unchanged", "crc_error", "timeout", "rate_limited", "no_tag",
                "i2c_error", "verify_failed", "bad_record", "low_battery", "supply_fault", "too_large",
                "nfc_unsupported", "error"]


class NfcStatusSensor(NodeEntity, SensorEntity):
    """Result of the last NFC record write (nfc_done) or of the set_nfc command."""

    _attr_device_class = SensorDeviceClass.ENUM
    _attr_options = NFC_STATUSES
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, coordinator: BridgeCoordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "nfc_status")

    @property
    def native_value(self) -> str:
        status = self.coordinator.nfc_status.get(self.eui, "idle")
        return status if status in NFC_STATUSES else "error"
