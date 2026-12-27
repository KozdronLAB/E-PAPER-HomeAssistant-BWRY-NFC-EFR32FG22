# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 3.1: config flow - pick the controller's ESPHome entry (requirement "Konfiguracja przez wybór koordynatora")."""
from __future__ import annotations

from homeassistant.config_entries import SOURCE_USER
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType

from custom_components.bwry22.const import DOMAIN


async def _pick(hass: HomeAssistant, ctrl):
    res = await hass.config_entries.flow.async_init(DOMAIN, context={"source": SOURCE_USER})
    assert res["type"] is FlowResultType.FORM and res["step_id"] == "user"
    return await hass.config_entries.flow.async_configure(res["flow_id"], {"esphome_entry_id": ctrl.entry.entry_id})


async def test_bridge_mode_creates_entry_and_syncs(hass: HomeAssistant, controller) -> None:
    controller.fake.handle("adopt", {"eui": "28dba7fffefc9366"})
    res = await _pick(hass, controller)
    assert res["type"] is FlowResultType.CREATE_ENTRY
    assert res["title"] == "koordynator-bwry22"
    assert res["data"] == {"esphome_entry_id": controller.entry.entry_id}
    await hass.async_block_till_done()
    entry = res["result"]
    assert entry.unique_id == "02:00:00:b2:22:01"
    coord = entry.runtime_data
    assert coord.synced and "28dba7fffefc9366" in coord.nodes
    assert [a for a, _ in controller.fake.calls].count("sync") == 1


async def test_slot_mode_aborts_with_migration_link(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(mode="slots")
    res = await _pick(hass, ctrl)
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "not_bridge"
    assert "migracja-most" in res["description_placeholders"]["migration_url"]
    assert hass.config_entries.async_entries(DOMAIN) == []


async def test_slot_mode_with_export_is_recognised(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(mode="slots_export")
    res = await _pick(hass, ctrl)
    assert res["type"] is FlowResultType.FORM and res["step_id"] == "slot_export"  # migration branch (task 8.1)
    assert hass.config_entries.async_entries(DOMAIN) == []


async def test_same_controller_twice(hass: HomeAssistant, controller) -> None:
    assert (await _pick(hass, controller))["type"] is FlowResultType.CREATE_ENTRY
    await hass.async_block_till_done()
    res = await _pick(hass, controller)
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "already_configured"
    assert len(hass.config_entries.async_entries(DOMAIN)) == 1


async def test_offline_controller_shows_error(hass: HomeAssistant, controller) -> None:
    controller.set_available(False)
    controller.unregister()  # ESPHome removes the device's actions while it is offline
    res = await _pick(hass, controller)
    assert res["type"] is FlowResultType.FORM and res["errors"] == {"base": "not_connected"}
    controller.set_available(True)
    controller.register()
    res = await hass.config_entries.flow.async_configure(res["flow_id"],
                                                         {"esphome_entry_id": controller.entry.entry_id})
    assert res["type"] is FlowResultType.CREATE_ENTRY


async def test_no_esphome_entries(hass: HomeAssistant) -> None:
    res = await hass.config_entries.flow.async_init(DOMAIN, context={"source": SOURCE_USER})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "no_esphome"


async def test_reconfigure_reloads_and_resyncs(hass: HomeAssistant, controller, entry, make_controller) -> None:
    n = [a for a, _ in controller.fake.calls].count("sync")
    res = await entry.start_reconfigure_flow(hass)
    assert res["type"] is FlowResultType.FORM and res["step_id"] == "user"
    res = await hass.config_entries.flow.async_configure(res["flow_id"],
                                                         {"esphome_entry_id": controller.entry.entry_id})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "reconfigure_successful"
    await hass.async_block_till_done()
    assert [a for a, _ in controller.fake.calls].count("sync") == n + 1
    other = make_controller("inny", "02:00:00:b2:22:77")
    res = await entry.start_reconfigure_flow(hass)
    res = await hass.config_entries.flow.async_configure(res["flow_id"], {"esphome_entry_id": other.entry.entry_id})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "wrong_controller"
