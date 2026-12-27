# SPDX-License-Identifier: GPL-3.0-or-later
"""Fix flows of the Repairs issues.

Only "display missing in the controller" (`orphan_device`) is fixable by the user: add it again (adopt) or remove
the HA device. The other issues (table full, no events, controller offline, incompatible proto) disappear by
themselves once their cause is gone (see bridge.py).
"""
from __future__ import annotations

from typing import Any

import voluptuous as vol

from homeassistant.components.repairs import RepairsFlow
from homeassistant.config_entries import ConfigEntryState
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResult
from homeassistant.helpers import device_registry as dr, issue_registry as ir

from .bridge import BridgeError
from .const import DOMAIN, ERR_NO_RESPONSE, ERR_NOT_CONNECTED, ISSUE_ORPHAN


class OrphanDeviceRepairFlow(RepairsFlow):
    """Display device in HA without an entry in the controller table."""

    def __init__(self, entry_id: str, eui: str) -> None:
        self.entry_id = entry_id
        self.eui = eui

    def _placeholders(self) -> dict[str, str]:
        return {"eui": self.eui}

    async def async_step_init(self, user_input: dict[str, Any] | None = None) -> FlowResult:
        return self.async_show_menu(step_id="init", menu_options=["readd", "remove"],
                                    description_placeholders=self._placeholders())

    async def async_step_readd(self, user_input: dict[str, Any] | None = None) -> FlowResult:
        errors: dict[str, str] = {}
        if user_input is not None:
            entry = self.hass.config_entries.async_get_entry(self.entry_id)
            if entry is None or entry.state is not ConfigEntryState.LOADED:
                errors["base"] = ERR_NOT_CONNECTED
            else:
                try:
                    await entry.runtime_data.async_adopt(self.eui)
                except BridgeError as err:
                    errors["base"] = err.reason if err.reason in (
                        "table_full", "budget", ERR_NOT_CONNECTED, ERR_NO_RESPONSE) else "unknown"
                else:
                    return self.async_create_entry(data={})
        return self.async_show_form(step_id="readd", data_schema=vol.Schema({}), errors=errors,
                                    description_placeholders=self._placeholders())

    async def async_step_remove(self, user_input: dict[str, Any] | None = None) -> FlowResult:
        if user_input is not None:
            reg = dr.async_get(self.hass)
            if dev := reg.async_get_device_by_identifier((DOMAIN, self.eui), self.entry_id):
                reg.async_remove_device(dev.id)
            entry = self.hass.config_entries.async_get_entry(self.entry_id)
            if entry is not None and entry.state is ConfigEntryState.LOADED:
                entry.runtime_data.store.remove_node(self.eui)
            ir.async_delete_issue(self.hass, DOMAIN, ISSUE_ORPHAN.format(self.entry_id, self.eui))
            return self.async_create_entry(data={})
        return self.async_show_form(step_id="remove", data_schema=vol.Schema({}),
                                    description_placeholders=self._placeholders())


async def async_create_fix_flow(hass: HomeAssistant, issue_id: str,
                                data: dict[str, str | int | float | None] | None) -> RepairsFlow:
    """Fix flow for a fixable issue of this integration."""
    if issue_id.startswith("orphan_") and data and "eui" in data:
        return OrphanDeviceRepairFlow(str(data["entry_id"]), str(data["eui"]))
    raise ValueError(f"no fix flow for {issue_id}")
