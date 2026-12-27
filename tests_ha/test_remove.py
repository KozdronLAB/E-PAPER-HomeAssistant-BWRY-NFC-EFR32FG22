# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 3.5: removing a display device; table entries without a device and devices without a table entry."""
from __future__ import annotations

from homeassistant.config_entries import SOURCE_INTEGRATION_DISCOVERY
from homeassistant.core import HomeAssistant
from homeassistant.helpers import device_registry as dr, issue_registry as ir
from homeassistant.setup import async_setup_component

EUI = "28dba7fffefc9366"


async def _ws_remove(hass: HomeAssistant, hass_ws_client, entry, device_id: str) -> dict:
    assert await async_setup_component(hass, "config", {})
    client = await hass_ws_client(hass)
    await client.send_json_auto_id({"type": "config/device_registry/remove", "device_id": device_id})
    return await client.receive_json()


async def test_remove_display(hass: HomeAssistant, hass_ws_client, controller, entry) -> None:
    coord = entry.runtime_data
    await coord.async_adopt(EUI, "Kuchnia")
    await hass.async_block_till_done()
    dev = coord.node_devices()[EUI]
    resp = await _ws_remove(hass, hass_ws_client, entry, dev.id)
    assert resp["success"], resp
    await hass.async_block_till_done()
    assert EUI not in controller.fake.table and EUI not in coord.nodes
    assert dr.async_get(hass).async_get(dev.id) is None
    assert not coord.store.has_node(EUI)
    # the EUI can be discovered again in pairing mode
    controller.fake.discover(EUI)
    await hass.async_block_till_done()
    assert [f for f in hass.config_entries.flow.async_progress_by_handler("bwry22")
            if f["context"]["source"] == SOURCE_INTEGRATION_DISCOVERY]


async def test_remove_while_offline_is_refused(hass: HomeAssistant, hass_ws_client, controller, entry) -> None:
    coord = entry.runtime_data
    await coord.async_adopt(EUI, "Kuchnia")
    dev = coord.node_devices()[EUI]
    controller.set_available(False)
    controller.unregister()
    await hass.async_block_till_done()
    resp = await _ws_remove(hass, hass_ws_client, entry, dev.id)
    assert not resp["success"]
    assert "not_connected" in resp["error"]["message"]
    assert dr.async_get(hass).async_get(dev.id) is not None
    assert EUI in controller.fake.table


async def test_remove_unknown_eui_succeeds(hass: HomeAssistant, hass_ws_client, controller, entry) -> None:
    coord = entry.runtime_data
    await coord.async_adopt(EUI)
    dev = coord.node_devices()[EUI]
    del controller.fake.table[EUI]  # gone from the controller without an event
    resp = await _ws_remove(hass, hass_ws_client, entry, dev.id)
    assert resp["success"], resp
    assert dr.async_get(hass).async_get(dev.id) is None


async def test_controller_device_cannot_be_removed(hass: HomeAssistant, hass_ws_client, controller,
                                                   entry) -> None:
    dev = dr.async_get(hass).async_get_device_by_identifier(("bwry22", f"controller_{entry.unique_id}"),
                                                            entry.entry_id)
    resp = await _ws_remove(hass, hass_ws_client, entry, dev.id)
    assert not resp["success"]


async def test_table_entry_without_device_gets_default_device(hass: HomeAssistant, controller,
                                                              add_entry) -> None:
    controller.fake.handle("adopt", {"eui": EUI})
    controller.fake.table[EUI].update(origin_slot="3", fw="8")
    entry = await add_entry(controller)
    coord = entry.runtime_data
    dev = coord.node_devices()[EUI]
    assert dev.name == "E-paper FC9366" and dev.sw_version == "0x0008"
    assert coord.store.node(EUI)["origin_slot"] == 3 and coord.store.node(EUI)["content"]["source"] == "text"


async def test_device_without_table_entry_raises_repair(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    await coord.async_adopt(EUI, "Kuchnia")
    del controller.fake.table[EUI]  # e.g. controller NVS erased
    coord.async_request_sync()
    await hass.async_block_till_done()
    issue = ir.async_get(hass).async_get_issue("bwry22", f"orphan_{entry.entry_id}_{EUI}")
    assert issue is not None and issue.translation_placeholders["name"] == "Kuchnia"
    assert EUI in coord.node_devices()  # not removed silently
    controller.fake.handle("adopt", {"eui": EUI})  # added again -> repair disappears
    coord.async_request_sync()
    await hass.async_block_till_done()
    assert ir.async_get(hass).async_get_issue("bwry22", f"orphan_{entry.entry_id}_{EUI}") is None
