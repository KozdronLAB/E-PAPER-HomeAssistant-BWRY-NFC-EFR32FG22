# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 5.5: content entities (source, lines, accent, URL, period, refresh, status) and the screen preview."""
from __future__ import annotations


import pytest
from homeassistant.core import HomeAssistant
from homeassistant.helpers import entity_registry as er

EUI = "28dba7fffefc9366"


def _eid(hass: HomeAssistant, platform: str, key: str) -> str:
    eid = er.async_get(hass).async_get_entity_id(platform, "bwry22", f"{EUI}_{key}")
    assert eid, key
    return eid


def _puts(fake) -> list[dict]:
    return [d for a, d in fake.calls if a == "put_frame"]


async def _settle(hass: HomeAssistant, entry) -> None:
    await hass.async_block_till_done()
    for task in list(entry.runtime_data.frames._refreshing.values()):
        await task
    await hass.async_block_till_done()


@pytest.fixture
async def node_entry(hass: HomeAssistant, controller, add_entry):
    controller.fake.handle("adopt", {"eui": EUI})
    return await add_entry(controller)


async def test_change_text_line_sends_frame(hass: HomeAssistant, controller, node_entry) -> None:
    assert hass.states.get(_eid(hass, "select", "content_source")).state == "text"
    assert hass.states.get(_eid(hass, "sensor", "content_status")).state == "idle"
    await hass.services.async_call("text", "set_value", {"entity_id": _eid(hass, "text", "line1"),
                                                         "value": "Zażółć"}, blocking=True)
    await _settle(hass, node_entry)
    assert len(_puts(controller.fake)) == 1
    assert hass.states.get(_eid(hass, "text", "line1")).state == "Zażółć"
    assert hass.states.get(_eid(hass, "sensor", "content_status")).state == "sent"
    # URL changes do not re-render while the source is Text
    await hass.services.async_call("text", "set_value", {"entity_id": _eid(hass, "text", "image_url"),
                                                         "value": "http://puppet:10000/x"}, blocking=True)
    await _settle(hass, node_entry)
    assert len(_puts(controller.fake)) == 1
    await hass.services.async_call("select", "select_option", {"entity_id": _eid(hass, "select", "accent"),
                                                               "option": "yellow"}, blocking=True)
    await _settle(hass, node_entry)
    assert len(_puts(controller.fake)) == 2


async def test_settings_survive_restart(hass: HomeAssistant, controller, node_entry, aioclient_mock) -> None:
    aioclient_mock.get("http://puppet:10000/dash", status=500)
    for platform, key, service, data in (
            ("text", "image_url", "set_value", {"value": "http://puppet:10000/dash"}),
            ("number", "refresh_period", "set_value", {"value": 15}),
            ("select", "content_source", "select_option", {"option": "dashboard"})):
        await hass.services.async_call(platform, service, {"entity_id": _eid(hass, platform, key), **data},
                                       blocking=True)
    await _settle(hass, node_entry)
    assert hass.states.get(_eid(hass, "sensor", "content_status")).state == "http_error"
    assert await hass.config_entries.async_reload(node_entry.entry_id)  # same store path as an HA restart
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "select", "content_source")).state == "dashboard"
    assert hass.states.get(_eid(hass, "text", "image_url")).state == "http://puppet:10000/dash"
    assert hass.states.get(_eid(hass, "number", "refresh_period")).state == "15"
    assert EUI in node_entry.runtime_data.frames._timers


async def test_refresh_button_and_preview(hass: HomeAssistant, hass_client, controller, node_entry) -> None:
    eid = _eid(hass, "image", "screen_preview")
    first = hass.states.get(eid).state
    await hass.services.async_call("button", "press", {"entity_id": _eid(hass, "button", "refresh")},
                                   blocking=True)
    await _settle(hass, node_entry)
    crc = _puts(controller.fake)[-1]["crc"]
    assert hass.states.get(eid).state == first  # not confirmed yet
    controller.fake.checkin(EUI, crc=crc, img=3)
    await hass.async_block_till_done()
    st = hass.states.get(eid)
    assert st.state != first  # new last-updated timestamp
    client = await hass_client()
    resp = await client.get(st.attributes["entity_picture"])
    assert resp.status == 200
    body = await resp.read()
    assert body[:4] == b"\x89PNG"


async def test_content_controls_are_main_entities(hass: HomeAssistant, node_entry) -> None:
    """public-release-sales 1.2: source, lines, image URL, period and Refresh now sit in "Controls"."""
    from homeassistant.const import EntityCategory

    reg = er.async_get(hass)
    for platform, key in (("select", "content_source"), ("text", "line1"), ("text", "line2"), ("text", "line3"),
                          ("text", "image_url"), ("number", "refresh_period"), ("button", "refresh")):
        assert reg.async_get(_eid(hass, platform, key)).entity_category is None, key
    for platform, key in (("select", "accent"), ("number", "interval"), ("number", "led_duration"),
                          ("button", "identify")):
        assert reg.async_get(_eid(hass, platform, key)).entity_category is EntityCategory.CONFIG, key
