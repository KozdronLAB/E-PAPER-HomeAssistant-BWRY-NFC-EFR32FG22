# SPDX-License-Identifier: GPL-3.0-or-later
"""Group 4: display state entities and simple control (sensors, connection, interval, identify, LEDs)."""
from __future__ import annotations

from datetime import timedelta
import logging
import time

import pytest
from homeassistant.const import STATE_OFF, STATE_ON, STATE_UNAVAILABLE, STATE_UNKNOWN
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers import entity_registry as er
from homeassistant.util import dt as dt_util
from pytest_homeassistant_custom_component.common import async_fire_time_changed

EUI = "28dba7fffefc9366"


def _eid(hass: HomeAssistant, platform: str, key: str) -> str:
    eid = er.async_get(hass).async_get_entity_id(platform, "bwry22", f"{EUI}_{key}")
    assert eid, key
    return eid


def _state(hass: HomeAssistant, platform: str, key: str) -> str:
    return hass.states.get(_eid(hass, platform, key)).state


@pytest.fixture
async def node_entry(hass: HomeAssistant, controller, add_entry):
    controller.fake.handle("adopt", {"eui": EUI})
    controller.fake.table[EUI].update(fw="8", ota="1", nfc_caps="1", interval="60")
    entry = await add_entry(controller)
    # enable the entities that are disabled by default and reload
    reg = er.async_get(hass)
    for ent in er.async_entries_for_config_entry(reg, entry.entry_id):
        if ent.disabled_by is not None:
            reg.async_update_entity(ent.entity_id, disabled_by=None)
    # HA reloads the entry itself 30 s after entities were enabled
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(seconds=31))
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "sensor", "checkins")) is not None
    return entry


# ------------------------------------------------------------------ 4.1
async def test_checkin_values(hass: HomeAssistant, controller, node_entry) -> None:
    before = time.time()
    controller.fake.checkin(EUI, batt_mv=2950, rssi=-71, temp_c="21.50", fw=8, lqi=200)
    await hass.async_block_till_done()
    assert float(_state(hass, "sensor", "battery_voltage")) == 2.95
    assert _state(hass, "sensor", "battery") == "92"  # (2.95-2.4)/0.6
    assert _state(hass, "sensor", "rssi") == "-71"
    assert float(_state(hass, "sensor", "temperature")) == 21.5
    assert _state(hass, "sensor", "firmware") == "0x0008"
    assert _state(hass, "sensor", "checkins") == "1"
    contact = dt_util.parse_datetime(_state(hass, "sensor", "last_contact"))
    assert contact.timestamp() >= int(before)
    reg = er.async_get(hass)
    for key, diag in (("battery_voltage", True), ("battery", False), ("rssi", True), ("temperature", False),
                      ("last_contact", True), ("checkins", True), ("firmware", True)):
        assert (reg.async_get(_eid(hass, "sensor", key)).entity_category is not None) is diag, key


async def test_no_measurement_is_unknown(hass: HomeAssistant, controller, node_entry) -> None:
    controller.fake.checkin(EUI, batt_mv=0, temp_c="", rssi=-60)
    await hass.async_block_till_done()
    assert _state(hass, "sensor", "battery_voltage") == STATE_UNKNOWN
    assert _state(hass, "sensor", "battery") == STATE_UNKNOWN
    assert _state(hass, "sensor", "temperature") == STATE_UNKNOWN


async def test_default_enabled_set(hass: HomeAssistant, controller, add_entry) -> None:
    controller.fake.handle("adopt", {"eui": EUI})
    await add_entry(controller)
    reg = er.async_get(hass)
    disabled = {e.unique_id.removeprefix(f"{EUI}_") for e in reg.entities.values()
                if e.unique_id.startswith(EUI) and e.disabled_by is not None}
    assert disabled == {"checkins", "firmware", "lqi"}


# ------------------------------------------------------------------ 4.2
async def test_connection_after_silence(hass: HomeAssistant, controller, node_entry, freezer) -> None:
    controller.fake.checkin(EUI, batt_mv=2950, interval=60)
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "connection") == STATE_ON
    freezer.tick(timedelta(seconds=170))  # < 3 min (2.5 x 60 s = 150 s is below the minimum)
    async_fire_time_changed(hass)
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "connection") == STATE_ON
    freezer.tick(timedelta(seconds=70))  # 4 min without a checkin
    async_fire_time_changed(hass)
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "connection") == STATE_OFF
    assert float(_state(hass, "sensor", "battery_voltage")) == 2.95  # last values kept
    controller.fake.checkin(EUI, batt_mv=2940, interval=600)
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "connection") == STATE_ON
    freezer.tick(timedelta(seconds=1000))  # 2.5 x 600 s = 1500 s
    async_fire_time_changed(hass)
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "connection") == STATE_ON


async def test_unavailable_with_controller_offline(hass: HomeAssistant, controller, node_entry) -> None:
    controller.fake.checkin(EUI, batt_mv=2950)
    await hass.async_block_till_done()
    controller.set_available(False)
    controller.unregister()
    await hass.async_block_till_done()
    for platform, key in (("sensor", "battery"), ("binary_sensor", "connection"),
                          ("binary_sensor", "screen_current")):
        assert _state(hass, platform, key) == STATE_UNAVAILABLE, key


async def test_screen_current(hass: HomeAssistant, controller, node_entry) -> None:
    coord = node_entry.runtime_data
    assert _state(hass, "binary_sensor", "screen_current") == STATE_UNKNOWN
    coord.expected_crc[EUI] = "0badc0de"
    controller.fake.checkin(EUI, crc="00000000")
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "screen_current") == STATE_OFF
    controller.fake.checkin(EUI, crc="0badc0de")
    await hass.async_block_till_done()
    assert _state(hass, "binary_sensor", "screen_current") == STATE_ON


# ------------------------------------------------------------------ 4.3
async def test_interval_change_confirmed_by_checkin(hass: HomeAssistant, controller, node_entry) -> None:
    eid = _eid(hass, "number", "interval")
    assert hass.states.get(eid).state == "60"
    await hass.services.async_call("number", "set_value", {"entity_id": eid, "value": 120}, blocking=True)
    assert controller.fake.calls[-1] == ("set_node", {"eui": EUI, "interval": 120, "image": -1,
                                                      "auto_update": -1})
    assert node_entry.runtime_data.store.node(EUI)["interval"] == 120
    controller.fake.checkin(EUI)  # the display applies it at its next check-in
    await hass.async_block_till_done()
    assert hass.states.get(eid).state == "120"


async def test_interval_rejected_keeps_state(hass: HomeAssistant, controller, node_entry, caplog) -> None:
    eid = _eid(hass, "number", "interval")
    node_entry.runtime_data.store.update_node(EUI, interval=60)
    controller.fake.handle("set_node", {"eui": EUI, "interval": 60, "image": -1, "auto_update": -1})
    orig = controller.fake.handle

    def reject(action, data):  # a controller with a narrower range than HA's validation
        if action == "set_node":
            controller.fake.calls.append((action, dict(data)))
            return controller.fake._error("set_node", EUI, "interval_range")
        return orig(action, data)

    controller.fake.handle = reject
    caplog.set_level(logging.WARNING)
    with pytest.raises(HomeAssistantError):
        await hass.services.async_call("number", "set_value", {"entity_id": eid, "value": 3000}, blocking=True)
    await hass.async_block_till_done()
    assert hass.states.get(eid).state == "60"
    assert node_entry.runtime_data.store.node(EUI)["interval"] == 60
    assert "interval_range" in caplog.text


async def test_identify(hass: HomeAssistant, controller, node_entry) -> None:
    await hass.services.async_call("button", "press", {"entity_id": _eid(hass, "button", "identify")},
                                   blocking=True)
    assert controller.fake.calls[-1] == ("led", {"eui": EUI, "mask": 8, "ms": 2000})


# ------------------------------------------------------------------ 4.4
def test_rgb_to_mask() -> None:
    from custom_components.bwry22.light import rgb_to_mask

    assert rgb_to_mask((255, 140, 0)) == 3
    assert rgb_to_mask((255, 0, 0)) == 1 and rgb_to_mask((0, 0, 200)) == 4
    assert rgb_to_mask((255, 255, 255)) == 7 and rgb_to_mask((0, 255, 255)) == 6
    assert rgb_to_mask((40, 10, 0)) == 1 and rgb_to_mask((0, 0, 0)) == 7


async def test_led_orange_then_off(hass: HomeAssistant, controller, node_entry, freezer) -> None:
    eid = _eid(hass, "light", "led_rgb")
    node_entry.runtime_data.store.update_node(EUI, led={"ms": 1500})
    await hass.services.async_call("light", "turn_on", {"entity_id": eid, "rgb_color": [255, 140, 0]},
                                   blocking=True)
    assert controller.fake.calls[-1] == ("led", {"eui": EUI, "mask": 3, "ms": 1500})
    st = hass.states.get(eid)
    assert st.state == STATE_ON and tuple(st.attributes["rgb_color"]) == (255, 255, 0)
    freezer.tick(timedelta(seconds=2))
    async_fire_time_changed(hass)
    await hass.async_block_till_done()
    assert hass.states.get(eid).state == STATE_OFF


async def test_led_white_and_cancel(hass: HomeAssistant, controller, node_entry) -> None:
    eid = _eid(hass, "light", "led_white")
    await hass.services.async_call("light", "turn_on", {"entity_id": eid}, blocking=True)
    assert controller.fake.calls[-1] == ("led", {"eui": EUI, "mask": 8, "ms": 2000})
    await hass.services.async_call("light", "turn_off", {"entity_id": eid}, blocking=True)
    assert controller.fake.calls[-1] == ("led", {"eui": EUI, "mask": 0, "ms": 0})
    assert hass.states.get(eid).state == STATE_OFF


async def test_led_duration_number(hass: HomeAssistant, controller, node_entry) -> None:
    eid = _eid(hass, "number", "led_duration")
    await hass.services.async_call("number", "set_value", {"entity_id": eid, "value": 4000}, blocking=True)
    assert hass.states.get(eid).state == "4000"
    await hass.services.async_call("light", "turn_on", {"entity_id": _eid(hass, "light", "led_white")},
                                   blocking=True)
    assert controller.fake.calls[-1][1]["ms"] == 4000
    with pytest.raises(Exception):  # noqa: B017 - out of range is rejected by HA
        await hass.services.async_call("number", "set_value", {"entity_id": eid, "value": 50}, blocking=True)
