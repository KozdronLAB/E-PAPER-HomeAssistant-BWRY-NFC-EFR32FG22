# SPDX-License-Identifier: GPL-3.0-or-later
"""Config flow: pick the controller's ESPHome device; discovered displays; options: add a display by EUI."""
from __future__ import annotations

import re
from typing import Any

import voluptuous as vol

from homeassistant.config_entries import (
    SOURCE_RECONFIGURE,
    ConfigEntry,
    ConfigEntryState,
    ConfigFlow,
    ConfigFlowResult,
    OptionsFlow,
)
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.selector import SelectOptionDict, SelectSelector, SelectSelectorConfig

from .bridge import BridgeError, default_name
from .const import (
    ACTION_SLOT_EXPORT,
    CONF_ESPHOME_ENTRY,
    CONF_EUI,
    CONF_NAME,
    CONF_SLOT_EXPORT,
    DOMAIN,
    ERR_NO_RESPONSE,
    ERR_NOT_CONNECTED,
    ESPHOME_DOMAIN,
    MIGRATION_DOC_URL,
)
from .migration import async_collect_slot_export
from .transport import esphome_has_action, esphome_prefix

_EUI_SEP = re.compile(r"[\s:\-]")
_EUI_RE = re.compile(r"^[0-9a-f]{16}$")


def normalize_eui(text: str) -> str | None:
    """16 hex digits, ':'/'-'/spaces allowed, any case -> 16 lowercase digits; None if malformed or zero."""
    eui = _EUI_SEP.sub("", text or "").lower()
    if not _EUI_RE.match(eui) or int(eui, 16) == 0:
        return None
    return eui


def _flow_error(err: BridgeError) -> str:
    """Form error key for a failed adopt."""
    if err.reason in ("table_full", "budget", "bad_eui", ERR_NOT_CONNECTED, ERR_NO_RESPONSE):
        return err.reason
    return "unknown"


def _controller_check(hass: HomeAssistant, esphome_entry_id: str) -> str | None:
    """None if the ESPHome entry is a controller in bridge mode, otherwise an abort/error reason."""
    esp = hass.config_entries.async_get_entry(esphome_entry_id)
    if esp is None:
        return "not_connected"
    if esphome_has_action(hass, esphome_entry_id, "sync"):
        return None
    if esphome_prefix(hass, esphome_entry_id) is None or not getattr(getattr(esp, "runtime_data", None),
                                                                     "available", False):
        return "not_connected"
    if esphome_has_action(hass, esphome_entry_id, ACTION_SLOT_EXPORT):
        return "slot_mode_export"
    return "not_bridge"


class Bwry22ConfigFlow(ConfigFlow, domain=DOMAIN):
    """One config entry per controller (unique_id = ESPHome unique_id / MAC)."""

    VERSION = 1

    def __init__(self) -> None:
        self._disc: dict[str, Any] = {}
        self._esp_id = ""

    # ------------------------------------------------------------ controller
    def _esphome_options(self) -> list[SelectOptionDict]:
        return [SelectOptionDict(value=e.entry_id, label=e.title)
                for e in self.hass.config_entries.async_entries(ESPHOME_DOMAIN, include_ignore=False,
                                                                include_disabled=False)]

    async def async_step_user(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        options = self._esphome_options()
        if not options:
            return self.async_abort(reason="no_esphome")
        errors: dict[str, str] = {}
        if user_input is not None:
            esp_id = user_input[CONF_ESPHOME_ENTRY]
            esp = self.hass.config_entries.async_get_entry(esp_id)
            if esp is not None:
                await self.async_set_unique_id(esp.unique_id or esp.entry_id)
                if self.source == SOURCE_RECONFIGURE:
                    self._abort_if_unique_id_mismatch(reason="wrong_controller")
                else:
                    self._abort_if_unique_id_configured()
            problem = _controller_check(self.hass, esp_id)
            if problem == "not_connected":
                errors["base"] = "not_connected"
            elif problem == "slot_mode_export":
                # migration (design decision 4): save the slot settings first, switch the YAML to bridge mode later
                self._esp_id = esp_id
                return await self.async_step_slot_export()
            elif problem == "not_bridge":
                return self.async_abort(reason="not_bridge",
                                        description_placeholders={"migration_url": MIGRATION_DOC_URL})
            elif self.source == SOURCE_RECONFIGURE:
                return self.async_update_reload_and_abort(self._get_reconfigure_entry(),
                                                          data_updates={CONF_ESPHOME_ENTRY: esp_id})
            else:
                return self.async_create_entry(title=esp.title, data={CONF_ESPHOME_ENTRY: esp_id})
        default = (self._get_reconfigure_entry().data[CONF_ESPHOME_ENTRY]
                   if self.source == SOURCE_RECONFIGURE else options[0]["value"])
        return self.async_show_form(
            step_id="user", errors=errors,
            data_schema=vol.Schema({vol.Required(CONF_ESPHOME_ENTRY, default=default):
                                    SelectSelector(SelectSelectorConfig(options=options))}),
            description_placeholders={"migration_url": MIGRATION_DOC_URL})

    async def async_step_reconfigure(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Re-pick the ESPHome entry of the same controller (e.g. after switching to mode: bridge)."""
        return await self.async_step_user(user_input)

    # ------------------------------------------------------------ migration from slot mode
    async def async_step_slot_export(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Controller in slot mode with `slot_export: true`: save its slot settings for the migration."""
        errors: dict[str, str] = {}
        esp = self.hass.config_entries.async_get_entry(self._esp_id)
        if user_input is not None and esp is not None:
            try:
                slots = await async_collect_slot_export(self.hass, self._esp_id)
            except BridgeError as err:
                errors["base"] = err.reason if err.reason in (ERR_NOT_CONNECTED, ERR_NO_RESPONSE) else "unknown"
            else:
                placeholders = {"count": str(len(slots)), "migration_url": MIGRATION_DOC_URL}
                if self.source == SOURCE_RECONFIGURE:
                    entry = self._get_reconfigure_entry()
                    self.hass.config_entries.async_update_entry(
                        entry, data={**entry.data, CONF_ESPHOME_ENTRY: self._esp_id, CONF_SLOT_EXPORT: slots})
                    self.hass.config_entries.async_schedule_reload(entry.entry_id)
                    return self.async_abort(reason="slot_export_saved", description_placeholders=placeholders)
                return self.async_create_entry(title=esp.title, description="slot_export_saved",
                                               description_placeholders=placeholders,
                                               data={CONF_ESPHOME_ENTRY: self._esp_id, CONF_SLOT_EXPORT: slots})
        return self.async_show_form(step_id="slot_export", errors=errors, data_schema=vol.Schema({}),
                                    description_placeholders={"migration_url": MIGRATION_DOC_URL})

    # ------------------------------------------------------------ discovered display
    async def async_step_integration_discovery(self, discovery_info: dict[str, Any]) -> ConfigFlowResult:
        """`discovered` from a controller in pairing mode: offer adding (no device before confirmation)."""
        eui = discovery_info["eui"]
        await self.async_set_unique_id(eui)
        self._abort_if_unique_id_configured()
        self._disc = dict(discovery_info)
        self.context["title_placeholders"] = {"eui": eui}
        return await self.async_step_confirm()

    async def async_step_confirm(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        eui = self._disc["eui"]
        errors: dict[str, str] = {}
        if user_input is not None:
            parent = self.hass.config_entries.async_get_entry(self._disc["entry_id"])
            if parent is None or parent.state is not ConfigEntryState.LOADED:
                return self.async_abort(reason="controller_gone")
            try:
                await parent.runtime_data.async_adopt(eui, user_input.get(CONF_NAME) or None, self.flow_id)
            except BridgeError as err:
                if err.reason == "table_full":
                    return self.async_abort(reason="table_full")
                errors["base"] = _flow_error(err)
            else:
                return self.async_abort(reason="display_added",
                                        description_placeholders={"name": user_input.get(CONF_NAME) or eui})
        return self.async_show_form(
            step_id="confirm", errors=errors,
            description_placeholders={"eui": eui, "rssi": str(self._disc.get("rssi", "")),
                                      "fw": str(self._disc.get("fw", ""))},
            data_schema=vol.Schema({vol.Optional(CONF_NAME, default=default_name(eui)): str}))

    @staticmethod
    @callback
    def async_get_options_flow(config_entry: ConfigEntry) -> OptionsFlow:
        return Bwry22OptionsFlow()


class Bwry22OptionsFlow(OptionsFlow):
    """Add a display by EUI (manual alternative to the pairing discovery)."""

    async def async_step_init(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        errors: dict[str, str] = {}
        if user_input is not None:
            eui = normalize_eui(user_input.get(CONF_EUI, ""))
            if eui is None:
                errors[CONF_EUI] = "bad_eui"
            elif self.config_entry.state is not ConfigEntryState.LOADED:
                errors["base"] = "not_connected"
            else:
                try:
                    await self.config_entry.runtime_data.async_adopt(eui, user_input.get(CONF_NAME) or None)
                except BridgeError as err:
                    errors["base"] = _flow_error(err)
                else:
                    return self.async_create_entry(data=dict(self.config_entry.options))
        return self.async_show_form(step_id="init", errors=errors, data_schema=vol.Schema({
            vol.Required(CONF_EUI): str,
            vol.Optional(CONF_NAME, default=""): str,
        }))
