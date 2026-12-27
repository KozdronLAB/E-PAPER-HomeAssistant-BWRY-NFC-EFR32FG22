# SPDX-License-Identifier: GPL-3.0-or-later
"""BWRY 2.2 HA: Home Assistant integration for the controller in bridge mode (contract proto: 1)."""
from __future__ import annotations

from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.exceptions import ConfigEntryError, HomeAssistantError
from homeassistant.helpers import device_registry as dr, entity_registry as er, issue_registry as ir

from .bridge import BridgeCoordinator, BridgeError
from .const import CONF_ESPHOME_ENTRY, CONF_SLOT_EXPORT, DOMAIN, PLATFORMS, REMOVED_CONTROLLER_KEYS
from .store import Bwry22Store

type Bwry22ConfigEntry = ConfigEntry[BridgeCoordinator]


async def async_setup_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry) -> bool:
    """Set up one controller."""
    esphome_entry_id = entry.data[CONF_ESPHOME_ENTRY]
    if hass.config_entries.async_get_entry(esphome_entry_id) is None:
        raise ConfigEntryError(translation_domain=DOMAIN, translation_key="esphome_entry_missing")
    store = Bwry22Store(hass, entry.entry_id)
    await store.async_load()
    if CONF_SLOT_EXPORT in entry.data:
        # slot settings saved by the migration branch of the config flow: from now on they live in the store
        store.set_slot_export(dict(entry.data[CONF_SLOT_EXPORT]))
        await store.async_flush()
        hass.config_entries.async_update_entry(
            entry, data={k: v for k, v in entry.data.items() if k != CONF_SLOT_EXPORT})
    coordinator = BridgeCoordinator(hass, entry, store, esphome_entry_id)
    entry.runtime_data = coordinator
    coordinator.async_ensure_controller_device()
    _async_remove_duplicate_entities(hass, entry)
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    await coordinator.async_start()
    return True


@callback
def _async_remove_duplicate_entities(hass: HomeAssistant, entry: Bwry22ConfigEntry) -> None:
    """Drop registry entries of 0.1.0 controller entities that duplicated the native ESPHome ones."""
    reg = er.async_get(hass)
    for platform, key in REMOVED_CONTROLLER_KEYS:
        if (eid := reg.async_get_entity_id(platform, DOMAIN, f"{entry.unique_id}_{key}")) is not None:
            reg.async_remove(eid)


async def async_unload_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry) -> bool:
    """Unload one controller."""
    ok = await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
    if ok:
        await entry.runtime_data.async_stop()
        await entry.runtime_data.store.async_flush()
    return ok


async def async_remove_entry(hass: HomeAssistant, entry: Bwry22ConfigEntry) -> None:
    """Entry deleted: drop its store and its Repairs issues."""
    await Bwry22Store(hass, entry.entry_id).async_remove()
    for (domain, issue_id) in list(ir.async_get(hass).issues):
        if domain == DOMAIN and entry.entry_id in issue_id:
            ir.async_delete_issue(hass, DOMAIN, issue_id)


async def async_remove_config_entry_device(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                                           device: dr.DeviceEntry) -> bool:
    """Device removed in HA: remove the display from the controller table first."""
    euis = [ident for dom, ident in device.identifiers if dom == DOMAIN]
    if not euis or (DOMAIN, euis[0]) == entry.runtime_data.controller_identifier:
        return False  # the controller device goes away with the entry
    coordinator = entry.runtime_data
    try:
        await coordinator.async_remove(euis[0])
    except BridgeError as err:
        raise HomeAssistantError(translation_domain=DOMAIN, translation_key="remove_failed",
                                 translation_placeholders={"reason": err.reason}) from err
    return True
