# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 8.1: migration from slot mode (requirement "Migracja z trybu slotów", design decision 4)."""
from __future__ import annotations

import asyncio
from datetime import timedelta

from homeassistant.config_entries import SOURCE_RECONFIGURE, SOURCE_USER
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.helpers import issue_registry as ir
from homeassistant.util import dt as dt_util
from pytest_homeassistant_custom_component.common import async_fire_time_changed

from custom_components.bwry22 import migration
from custom_components.bwry22.const import DOMAIN

EUI = "28dba7fffefc9366"
EUI2 = "0123456789abcdef"
SLOTS = [
    {"slot": "1", "eui": EUI, "name": "Kuchnia", "line1": "21,5 °C", "line2": "Wilgotność 40 %", "line3": "Okno zamknięte",
     "accent": "yellow", "interval": "120", "nfc_mode": "3", "nfc_url": "https://example.org/kuchnia", "nfc_state": "",
     "tap": "1", "auto_update": "0"},
    {"slot": "2", "eui": EUI2, "name": "Sypialnia", "line1": "Dobranoc", "line2": "", "line3": "", "accent": "red",
     "interval": "300", "nfc_mode": "0", "nfc_url": "", "nfc_state": "", "tap": "0", "auto_update": "1"},
]


async def _flow(hass: HomeAssistant, ctrl) -> dict:
    res = await hass.config_entries.flow.async_init(DOMAIN, context={"source": SOURCE_USER})
    res = await hass.config_entries.flow.async_configure(res["flow_id"], {"esphome_entry_id": ctrl.entry.entry_id})
    assert res["type"] is FlowResultType.FORM and res["step_id"] == "slot_export"
    assert "migracja-most" in res["description_placeholders"]["migration_url"]
    return res


def _import_slots(ctrl, slots: dict[str, int]) -> None:
    """The bridge core imports the slot table on its first start (origin_slot); no event reaches HA meanwhile."""
    ctrl.fake.mute = True
    for eui, slot in slots.items():
        ctrl.fake.handle("adopt", {"eui": eui})
        ctrl.fake.table[eui].update(origin_slot=str(slot), fw="8", interval="60")
    ctrl.fake.mute = False
    ctrl.fake.calls.clear()


async def _switch_to_bridge(hass: HomeAssistant, ctrl) -> None:
    """YAML switched to `mode: bridge` and installed: the device comes back with the bridge actions."""
    ctrl.unregister()
    ctrl.mode = "bridge"
    ctrl.register()
    await hass.async_block_till_done()
    for _ in range(20):  # background tasks of the migrated devices (set_node, set_tap)
        await asyncio.sleep(0)
    await hass.async_block_till_done()


async def test_migration_with_saved_settings(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(mode="slots_export")
    ctrl.fake.slots = [dict(s) for s in SLOTS]
    res = await _flow(hass, ctrl)
    res = await hass.config_entries.flow.async_configure(res["flow_id"], {})
    assert res["type"] is FlowResultType.CREATE_ENTRY
    assert res["description"] == "slot_export_saved" and res["description_placeholders"]["count"] == "2"
    await hass.async_block_till_done()
    entry = res["result"]
    coord = entry.runtime_data
    assert "slot_export" not in entry.data  # moved to the store
    assert set(coord.store.slot_export) == {"1", "2"}
    assert not coord.connected and coord.node_devices() == {}  # still slot mode: nothing taken over yet

    _import_slots(ctrl, {EUI: 1, EUI2: 2})
    await _switch_to_bridge(hass, ctrl)
    assert coord.synced
    devices = coord.node_devices()
    assert devices[EUI].name == "Kuchnia" and devices[EUI2].name == "Sypialnia"
    node = coord.store.node(EUI)
    assert node["content"] == {**node["content"], "source": "text", "line1": "21,5 °C", "line2": "Wilgotność 40 %",
                               "line3": "Okno zamknięte", "accent": "yellow"}
    assert node["interval"] == 120 and node["nfc"] == {"mode": 3, "url": "https://example.org/kuchnia"}
    assert node["content"]["url"] == "" and node["content"]["period"] == 0  # export without content fields
    assert node["tap"] is True and node["auto_update"] is False and node["origin_slot"] == 1
    assert coord.store.node(EUI2)["auto_update"] is True and coord.store.node(EUI2)["tap"] is False
    calls = ctrl.fake.calls
    assert ("set_node", {"eui": EUI, "interval": 120, "image": 1, "auto_update": 0}) in calls
    assert ("set_tap", {"eui": EUI, "enable": 1, "feedback": -1}) in calls
    assert ("set_tap", {"eui": EUI2, "enable": 0, "feedback": -1}) in calls
    assert not [a for a, _ in calls if a == "adopt"]  # no re-pairing
    assert hass.states.get("text.kuchnia_line_1").state == "21,5 °C"
    # the HA rendering of the text replaces the old slot picture
    task = coord.frames._refreshing.get(EUI)  # noqa: SLF001
    if task is not None:
        await task
    await hass.async_block_till_done()
    assert any(a == "put_frame" and d["eui"] == EUI for a, d in ctrl.fake.calls)


async def test_migration_without_saved_settings(hass: HomeAssistant, controller, add_entry) -> None:
    _import_slots(controller, {EUI: 1})
    entry = await add_entry(controller)
    coord = entry.runtime_data
    dev = coord.node_devices()[EUI]
    assert dev.name == "E-paper FC9366"
    node = coord.store.node(EUI)
    assert node["origin_slot"] == 1 and node["content"]["line1"] == "" and node["interval"] is None
    assert not node.get("migrated")


async def test_export_of_another_eui_is_not_applied(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(mode="slots_export")
    ctrl.fake.slots = [dict(SLOTS[0])]
    res = await hass.config_entries.flow.async_configure((await _flow(hass, ctrl))["flow_id"], {})
    await hass.async_block_till_done()
    coord = res["result"].runtime_data
    _import_slots(ctrl, {EUI2: 1})  # slot 1 holds a different display now
    await _switch_to_bridge(hass, ctrl)
    assert coord.node_devices()[EUI2].name == "E-paper ABCDEF"
    assert coord.store.node(EUI2)["content"]["line1"] == ""


async def test_export_without_answer(hass: HomeAssistant, make_controller, monkeypatch) -> None:
    monkeypatch.setattr(migration, "EXPORT_TIMEOUT", 0.05)
    ctrl = make_controller(mode="slots_export")
    ctrl.fake.mute = True
    res = await _flow(hass, ctrl)
    res = await hass.config_entries.flow.async_configure(res["flow_id"], {})
    assert res["type"] is FlowResultType.FORM and res["errors"] == {"base": "no_response"}
    assert hass.config_entries.async_entries(DOMAIN) == []


async def test_entry_left_in_slot_mode_raises_not_bridge(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(mode="slots_export")
    res = await hass.config_entries.flow.async_configure((await _flow(hass, ctrl))["flow_id"], {})
    await hass.async_block_till_done()
    entry = res["result"]
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(minutes=11))
    await hass.async_block_till_done()
    issue = ir.async_get(hass).async_get_issue(DOMAIN, f"controller_offline_{entry.entry_id}")
    assert issue is not None and issue.translation_key == "controller_not_bridge"
    await _switch_to_bridge(hass, ctrl)
    assert ir.async_get(hass).async_get_issue(DOMAIN, f"controller_offline_{entry.entry_id}") is None


async def test_reconfigure_saves_export_into_existing_entry(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(mode="slots_export")
    res = await hass.config_entries.flow.async_configure((await _flow(hass, ctrl))["flow_id"], {})
    await hass.async_block_till_done()
    entry = res["result"]
    ctrl.fake.slots = [dict(SLOTS[1])]
    res = await hass.config_entries.flow.async_init(DOMAIN, context={"source": SOURCE_RECONFIGURE,
                                                                     "entry_id": entry.entry_id})
    res = await hass.config_entries.flow.async_configure(res["flow_id"], {"esphome_entry_id": ctrl.entry.entry_id})
    assert res["step_id"] == "slot_export"
    res = await hass.config_entries.flow.async_configure(res["flow_id"], {})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "slot_export_saved"
    await hass.async_block_till_done()
    assert set(entry.runtime_data.store.slot_export) == {"2"}
    assert "slot_export" not in entry.data


async def test_migration_carries_content_settings(hass: HomeAssistant, make_controller, aioclient_mock) -> None:
    """public-release-sales 1.1: source Dashboard, image URL and refresh period come over from the slot export."""
    import io

    from PIL import Image

    png = io.BytesIO()
    Image.new("RGB", (212, 104), (255, 0, 0)).save(png, "PNG")
    aioclient_mock.get("http://puppet.local:10000/dom", content=png.getvalue())
    ctrl = make_controller(mode="slots_export")
    ctrl.fake.slots = [{**SLOTS[0], "source": "dashboard", "url": "http://puppet.local:10000/dom", "period": "15"},
                       {**SLOTS[1], "source": "text", "url": "", "period": "0"}]
    res = await hass.config_entries.flow.async_configure((await _flow(hass, ctrl))["flow_id"], {})
    await hass.async_block_till_done()
    coord = res["result"].runtime_data
    _import_slots(ctrl, {EUI: 1, EUI2: 2})
    await _switch_to_bridge(hass, ctrl)
    content = coord.store.node(EUI)["content"]
    assert content["source"] == "dashboard" and content["url"] == "http://puppet.local:10000/dom"
    assert content["period"] == 15 and content["line1"] == "21,5 °C"
    assert coord.store.node(EUI2)["content"]["source"] == "text"
    assert hass.states.get("select.kuchnia_content_source").state == "dashboard"
    assert hass.states.get("number.kuchnia_refresh_period").state == "15"
    task = coord.frames._refreshing.get(EUI)  # noqa: SLF001
    if task is not None:
        await task
    await hass.async_block_till_done()
    assert aioclient_mock.call_count >= 1  # the first frame comes from the image address
    assert any(a == "put_frame" and d["eui"] == EUI for a, d in ctrl.fake.calls)
