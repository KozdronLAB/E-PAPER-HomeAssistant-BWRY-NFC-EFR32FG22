# SPDX-License-Identifier: GPL-3.0-or-later
"""Update: display firmware - installed from check-ins, latest = release built into the controller (fw_release)."""
from __future__ import annotations

from typing import Any

from homeassistant.components.update import UpdateDeviceClass, UpdateEntity, UpdateEntityFeature
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Bwry22ConfigEntry
from .entity import NodeEntity, async_setup_node_entities, fw_text


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                            async_add_entities: AddConfigEntryEntitiesCallback) -> None:
    async_setup_node_entities(entry.runtime_data, async_add_entities, lambda c, eui: [FirmwareUpdate(c, eui)])


def _int(raw: Any) -> int:
    try:
        return int(raw or 0)
    except (TypeError, ValueError):
        return 0


class FirmwareUpdate(NodeEntity, UpdateEntity):
    """bwry22_fw_install; progress from `ota` events (offered/progress/done/installed/failed/rollback)."""

    _attr_device_class = UpdateDeviceClass.FIRMWARE
    _attr_supported_features = UpdateEntityFeature.INSTALL | UpdateEntityFeature.PROGRESS
    _attr_title = "BWRY 2.2 HA"

    def __init__(self, coordinator, eui: str) -> None:
        super().__init__(coordinator, eui, "firmware_update")
        self._progress: int | None = None
        self._in_progress = False

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self.async_on_remove(self.coordinator.async_add_event_listener(self._on_event))

    @property
    def installed_version(self) -> str | None:
        return fw_text(self.node.get("fw"))

    @property
    def latest_version(self) -> str | None:
        release = _int(self.coordinator.controller.get("fw_release"))
        if release <= 0:
            return self.installed_version  # nothing built into the controller: nothing to offer
        return fw_text(str(release))

    def version_is_newer(self, latest_version: str, installed_version: str) -> bool:
        return int(latest_version, 16) > int(installed_version, 16)

    @property
    def in_progress(self) -> bool:
        return self._in_progress

    @property
    def update_percentage(self) -> int | None:
        return self._progress if self._in_progress else None

    async def async_install(self, version: str | None, backup: bool, **kwargs: Any) -> None:
        latest, installed = self.latest_version, self.installed_version
        force = int(bool(latest and installed and latest == installed))
        await self.coordinator.async_call("fw_install", eui=self.eui, force=force)
        self._in_progress, self._progress = True, 0
        self.async_write_ha_state()

    @callback
    def _on_event(self, name: str, eui: str, data: dict[str, str]) -> None:
        if name != "ota" or eui != self.eui:
            return
        state = data.get("state", "")
        if state in ("offered", "progress", "done"):
            self._in_progress = True
            self._progress = 100 if state == "done" else _int(data.get("pct"))
        elif state in ("installed", "failed", "rollback"):
            self._in_progress, self._progress = False, None
            if state == "installed" and data.get("version") and (node := self.coordinator.nodes.get(self.eui)):
                node["fw"] = data["version"]
        self.async_write_ha_state()
