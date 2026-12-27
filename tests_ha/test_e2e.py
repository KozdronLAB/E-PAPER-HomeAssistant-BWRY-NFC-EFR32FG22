# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 10.1: end-to-end run on FakeBridge.

config flow -> discovery -> add -> text -> dashboard from a local server (aiohttp mock) -> LED -> NFC -> tap ->
firmware -> HA restart (entry reload, same store path) with a controller restart -> removal.
"""
from __future__ import annotations

import io

from PIL import Image, ImageDraw

from homeassistant.config_entries import SOURCE_INTEGRATION_DISCOVERY, SOURCE_USER
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.helpers import device_registry as dr, entity_registry as er, issue_registry as ir
from homeassistant.setup import async_setup_component

EUI = "28dba7fffefc9366"
DASH = "http://127.0.0.1:10000/kuchnia?viewport=212x104&format=png"


def _eid(hass: HomeAssistant, platform: str, key: str) -> str:
    eid = er.async_get(hass).async_get_entity_id(platform, "bwry22", f"{EUI}_{key}")
    assert eid, key
    return eid


def _png() -> bytes:
    im = Image.new("RGB", (212, 104), (255, 255, 255))
    d = ImageDraw.Draw(im)
    d.rectangle((0, 0, 211, 20), fill=(255, 0, 0))
    d.rectangle((10, 40, 120, 70), fill=(0, 0, 0))
    d.rectangle((0, 90, 211, 103), fill=(255, 255, 0))
    buf = io.BytesIO()
    im.save(buf, "PNG")
    return buf.getvalue()


async def _settle(hass: HomeAssistant, entry) -> None:
    await hass.async_block_till_done()
    for task in list(entry.runtime_data.frames._refreshing.values()):  # noqa: SLF001
        await task
    await hass.async_block_till_done()


def _puts(fake) -> list[dict]:
    return [d for a, d in fake.calls if a == "put_frame"]


async def _call(hass: HomeAssistant, domain: str, service: str, **data) -> None:
    await hass.services.async_call(domain, service, data, blocking=True)


async def test_end_to_end(hass: HomeAssistant, hass_ws_client, controller, aioclient_mock) -> None:
    fake = controller.fake
    # ------------------------------------------------ config flow
    res = await hass.config_entries.flow.async_init("bwry22", context={"source": SOURCE_USER})
    res = await hass.config_entries.flow.async_configure(res["flow_id"],
                                                         {"esphome_entry_id": controller.entry.entry_id})
    assert res["type"] is FlowResultType.CREATE_ENTRY
    entry = res["result"]
    await hass.async_block_till_done()
    coord = entry.runtime_data
    assert coord.synced and coord.node_devices() == {}

    # ------------------------------------------------ pairing + discovery + add
    await coord.async_call("pairing", enable=1)  # = the native "Pairing mode" switch of the ESPHome device
    assert fake.pairing
    fake.discover(EUI, fw=7, rssi=-58)
    await hass.async_block_till_done()
    flows = [f for f in hass.config_entries.flow.async_progress_by_handler("bwry22")
             if f["context"]["source"] == SOURCE_INTEGRATION_DISCOVERY]
    assert len(flows) == 1 and coord.node_devices() == {}  # nothing before the confirmation
    res = await hass.config_entries.flow.async_configure(flows[0]["flow_id"], {"name": "Kuchnia"})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "display_added"
    await _settle(hass, entry)
    dev = coord.node_devices()[EUI]
    assert dev.name == "Kuchnia" and EUI in fake.table
    fake.checkin(EUI, fw=7, ota=1, nfc_caps=1, batt_mv=2950, rssi=-58)
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "sensor", "battery")).state == "92"

    # ------------------------------------------------ text
    n = len(_puts(fake))
    await _call(hass, "text", "set_value", entity_id=_eid(hass, "text", "line1"), value="21,5 °C")
    await _settle(hass, entry)
    assert len(_puts(fake)) == n + 1
    crc = _puts(fake)[-1]["crc"]
    fake.checkin(EUI, crc=crc, img=3)
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "binary_sensor", "screen_current")).state == "on"

    # ------------------------------------------------ dashboard from a local server
    aioclient_mock.get(DASH, content=_png(), headers={"Content-Type": "image/png"})
    await _call(hass, "text", "set_value", entity_id=_eid(hass, "text", "image_url"), value=DASH)
    await _call(hass, "select", "select_option", entity_id=_eid(hass, "select", "content_source"), option="dashboard")
    await _settle(hass, entry)
    assert aioclient_mock.call_count >= 1
    assert _puts(fake)[-1]["crc"] != crc
    assert hass.states.get(_eid(hass, "sensor", "content_status")).state == "sent"
    crc = _puts(fake)[-1]["crc"]
    fake.checkin(EUI, crc=crc, img=3)
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "binary_sensor", "screen_current")).state == "on"

    # ------------------------------------------------ LED
    await _call(hass, "light", "turn_on", entity_id=_eid(hass, "light", "led_rgb"), rgb_color=[255, 0, 0])
    led = [d for a, d in fake.calls if a == "led"]
    assert led and led[-1]["eui"] == EUI and led[-1]["mask"] != 0

    # ------------------------------------------------ NFC
    await _call(hass, "text", "set_value", entity_id=_eid(hass, "text", "nfc_url"), value="https://example.org/k")
    await _call(hass, "select", "select_option", entity_id=_eid(hass, "select", "nfc_record"), option="custom_url")
    assert fake.calls[-1][0] == "set_nfc" and fake.calls[-1][1]["mode"] == 3
    fake.event("nfc_done", EUI, crc="12345678", result=0, blocks=4, detail=0)
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "sensor", "nfc_status")).state == "written"

    # ------------------------------------------------ tap (fw 7: no taps; after the update below fw 8 has them)
    # ------------------------------------------------ firmware
    upd = _eid(hass, "update", "firmware_update")
    assert hass.states.get(upd).state == "on"
    await _call(hass, "update", "install", entity_id=upd)
    assert fake.calls[-1] == ("fw_install", {"eui": EUI, "force": 0})
    for state, pct in (("offered", 0), ("progress", 50), ("done", 100), ("installed", 100)):
        fake.event("ota", EUI, state=state, pct=pct, version=8)
    fake.checkin(EUI, fw=8, crc=crc, img=3)
    await hass.async_block_till_done()
    assert hass.states.get(upd).state == "off" and hass.states.get(upd).attributes["installed_version"] == "0x0008"
    assert ("set_tap", {"eui": EUI, "enable": 1, "feedback": -1}) in fake.calls  # tap firmware: on by default
    calls: list = []
    hass.services.async_register("test", "record", lambda call: calls.append(call.data))
    assert await async_setup_component(hass, "automation", {"automation": {
        "trigger": {"platform": "device", "domain": "bwry22", "device_id": dev.id, "type": "nfc_tapped"},
        "action": {"service": "test.record", "data": {"kind": "{{ trigger.event.data.kind }}"}}}})
    fake.event("tap", EUI, kind="tap", count=1)
    await hass.async_block_till_done()
    assert calls == [{"kind": "tap"}]
    assert hass.states.get(_eid(hass, "event", "nfc_tap")).attributes["event_type"] == "tap"

    # ------------------------------------------------ HA restart (same store path) + controller restart
    fake.restart()
    syncs = [a for a, _ in fake.calls].count("sync")
    assert await hass.config_entries.async_reload(entry.entry_id)
    await hass.async_block_till_done()
    coord = entry.runtime_data
    assert coord.synced and [a for a, _ in fake.calls].count("sync") == syncs + 1
    assert list(coord.node_devices()) == [EUI] and coord.node_devices()[EUI].id == dev.id
    assert hass.states.get(_eid(hass, "select", "content_source")).state == "dashboard"
    assert hass.states.get(_eid(hass, "text", "line1")).state == "21,5 °C"
    assert hass.states.get(_eid(hass, "select", "nfc_record")).state == "custom_url"
    assert not [i for (d, i) in ir.async_get(hass).issues if d == "bwry22"]

    # ------------------------------------------------ removal
    assert await async_setup_component(hass, "config", {})
    client = await hass_ws_client(hass)
    await client.send_json_auto_id({"type": "config/device_registry/remove", "device_id": dev.id})
    resp = await client.receive_json()
    assert resp["success"], resp
    await hass.async_block_till_done()
    assert EUI not in fake.table and dr.async_get(hass).async_get(dev.id) is None
    assert not coord.store.has_node(EUI)
    assert not er.async_entries_for_device(er.async_get(hass), dev.id)
