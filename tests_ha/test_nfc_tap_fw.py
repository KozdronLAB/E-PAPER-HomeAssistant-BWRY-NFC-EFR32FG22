# SPDX-License-Identifier: GPL-3.0-or-later
"""Group 6: NFC record, taps (event, switch, device trigger, bus event), firmware update entity."""
from __future__ import annotations

import pytest
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers import entity_registry as er

EUI = "28dba7fffefc9366"
EUI_OLD = "0000000000000005"  # firmware without NFC record / taps


def _eid(hass: HomeAssistant, platform: str, key: str, eui: str = EUI) -> str | None:
    return er.async_get(hass).async_get_entity_id(platform, "bwry22", f"{eui}_{key}")


@pytest.fixture
async def entry(hass: HomeAssistant, controller, add_entry):
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    f.table[EUI].update(fw="8", ota="1", nfc_caps="1")
    f.handle("adopt", {"eui": EUI_OLD})
    f.table[EUI_OLD].update(fw="5", ota="1", nfc_caps="0")
    return await add_entry(controller)


# ------------------------------------------------------------------ 6.1
async def test_nfc_entities_only_with_nfc(hass: HomeAssistant, controller, entry) -> None:
    for platform, key in (("select", "nfc_record"), ("text", "nfc_url"), ("sensor", "nfc_status")):
        assert _eid(hass, platform, key) is not None, key
        assert _eid(hass, platform, key, EUI_OLD) is None, key
    # a display that reports NFC later (firmware update) gets the entities then
    controller.fake.checkin(EUI_OLD, nfc_caps=1)
    await hass.async_block_till_done()
    assert _eid(hass, "select", "nfc_record", EUI_OLD) is not None


async def test_nfc_record_and_status(hass: HomeAssistant, controller, entry) -> None:
    sel = _eid(hass, "select", "nfc_record")
    assert hass.states.get(sel).state == "keep"
    await hass.services.async_call("text", "set_value", {"entity_id": _eid(hass, "text", "nfc_url"),
                                                         "value": "https://example.com/kuchnia"}, blocking=True)
    await hass.services.async_call("select", "select_option", {"entity_id": sel, "option": "custom_url"},
                                   blocking=True)
    assert controller.fake.calls[-1] == ("set_nfc", {"eui": EUI, "mode": 3, "url": "https://example.com/kuchnia",
                                                     "state": "", "min_interval": 0})
    assert hass.states.get(sel).state == "custom_url"
    st = _eid(hass, "sensor", "nfc_status")
    assert hass.states.get(st).state == "queued"
    controller.fake.event("nfc_done", EUI, crc="12345678", result=0, blocks=4, detail=0)
    await hass.async_block_till_done()
    assert hass.states.get(st).state == "written"


async def test_nfc_size_reverts_select(hass: HomeAssistant, controller, entry) -> None:
    sel = _eid(hass, "select", "nfc_record")
    entry.runtime_data.store.update_node(EUI, nfc={"url": "https://example.com/" + "x" * 145})
    with pytest.raises(HomeAssistantError):
        await hass.services.async_call("select", "select_option", {"entity_id": sel, "option": "custom_url"},
                                       blocking=True)
    await hass.async_block_till_done()
    assert hass.states.get(sel).state == "keep"
    assert hass.states.get(_eid(hass, "sensor", "nfc_status")).state == "too_large"


# ------------------------------------------------------------------ 6.2
async def test_tap_automation(hass: HomeAssistant, controller, entry) -> None:
    from homeassistant.helpers import device_registry as dr
    from homeassistant.setup import async_setup_component

    dev = entry.runtime_data.node_devices()[EUI]
    dr.async_get(hass).async_update_device(dev.id, name_by_user="Drzwi")
    calls: list = []
    hass.services.async_register("test", "record", lambda call: calls.append(call.data))
    assert await async_setup_component(hass, "automation", {"automation": {
        "trigger": {"platform": "device", "domain": "bwry22", "device_id": dev.id, "type": "nfc_tapped"},
        "action": {"service": "test.record", "data": {"kind": "{{ trigger.event.data.kind }}"}}}})
    bus: list = []
    hass.bus.async_listen("bwry22_event", lambda ev: bus.append(ev.data))
    ev_id = _eid(hass, "event", "nfc_tap")
    assert _eid(hass, "event", "nfc_tap", EUI_OLD) is None
    before = hass.states.get(ev_id).state
    controller.fake.event("tap", EUI, kind="tap", count=5)
    await hass.async_block_till_done()
    st = hass.states.get(ev_id)
    assert st.state != before and st.attributes["event_type"] == "tap" and st.attributes["count"] == "5"
    assert len(calls) == 1 and calls[0]["kind"] == "tap"
    assert len(bus) == 1 and bus[0]["device_id"] == dev.id and bus[0]["type"] == "nfc_tapped"
    controller.fake.event("tap", EUI, kind="tap_late", count=6)
    await hass.async_block_till_done()
    assert len(calls) == 2 and hass.states.get(ev_id).attributes["event_type"] == "tap_late"


async def test_device_trigger_list(hass: HomeAssistant, controller, entry) -> None:
    from custom_components.bwry22.device_trigger import async_get_triggers

    dev = entry.runtime_data.node_devices()[EUI]
    assert [t["type"] for t in await async_get_triggers(hass, dev.id)] == ["nfc_tapped"]
    assert await async_get_triggers(hass, controller.device_id) == []


async def test_tap_switch_and_default_enable(hass: HomeAssistant, controller, entry) -> None:
    sw = _eid(hass, "switch", "tap_reporting")
    assert hass.states.get(sw).state == "off"
    controller.fake.checkin(EUI)  # first check-in of tap firmware: taps enabled by default
    await hass.async_block_till_done()
    assert ("set_tap", {"eui": EUI, "enable": 1, "feedback": -1}) in controller.fake.calls
    assert hass.states.get(sw).state == "on"
    await hass.services.async_call("switch", "turn_off", {"entity_id": sw}, blocking=True)
    assert controller.fake.calls[-1] == ("set_tap", {"eui": EUI, "enable": 0, "feedback": -1})
    assert hass.states.get(sw).state == "off"
    n = len(controller.fake.calls)
    controller.fake.checkin(EUI)  # not re-enabled once the user decided
    await hass.async_block_till_done()
    assert len(controller.fake.calls) == n


# ------------------------------------------------------------------ 6.3
async def test_install_new_release(hass: HomeAssistant, controller, add_entry) -> None:
    controller.fake.handle("adopt", {"eui": EUI})
    controller.fake.table[EUI].update(fw="7", ota="1")
    await add_entry(controller)
    eid = _eid(hass, "update", "firmware_update")
    st = hass.states.get(eid)
    assert st.state == "on"
    assert st.attributes["installed_version"] == "0x0007" and st.attributes["latest_version"] == "0x0008"
    await hass.services.async_call("update", "install", {"entity_id": eid}, blocking=True)
    assert controller.fake.calls[-1] == ("fw_install", {"eui": EUI, "force": 0})
    for state, pct in (("offered", 0), ("progress", 40), ("progress", 90)):
        controller.fake.event("ota", EUI, state=state, pct=pct, version=8)
        await hass.async_block_till_done()
    st = hass.states.get(eid)
    assert st.attributes["in_progress"] is True and st.attributes["update_percentage"] == 90
    controller.fake.event("ota", EUI, state="installed", pct=100, version=8)
    controller.fake.checkin(EUI, fw=8)
    await hass.async_block_till_done()
    st = hass.states.get(eid)
    assert st.state == "off" and st.attributes["installed_version"] == "0x0008"
    assert st.attributes["in_progress"] is False


async def test_no_release_built_in(hass: HomeAssistant, make_controller, add_entry) -> None:
    ctrl = make_controller(fw_release=0, caps="nfc,tap")
    ctrl.fake.handle("adopt", {"eui": EUI})
    ctrl.fake.table[EUI].update(fw="7", ota="1")
    await add_entry(ctrl)
    st = hass.states.get(_eid(hass, "update", "firmware_update"))
    assert st.state == "off"  # nothing to offer


async def test_install_errors_are_shown(hass: HomeAssistant, controller, add_entry) -> None:
    controller.fake.handle("adopt", {"eui": EUI})
    controller.fake.table[EUI].update(fw="2", ota="0")
    await add_entry(controller)
    with pytest.raises(HomeAssistantError) as err:
        await hass.services.async_call("update", "install", {"entity_id": _eid(hass, "update", "firmware_update")},
                                       blocking=True)
    assert "fw_unsupported" in str(err.value)
