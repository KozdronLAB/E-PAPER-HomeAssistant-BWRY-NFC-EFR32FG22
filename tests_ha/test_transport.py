# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 2.1: path S transport - service prefix from device_info, device_id filter, availability."""
from __future__ import annotations

from homeassistant.core import HomeAssistant

EUI = "28dba7fffefc9366"


async def test_two_controllers_do_not_mix(hass: HomeAssistant, make_controller, add_entry) -> None:
    a = make_controller("koordynator-a", "02:00:00:b2:22:0a")
    b = make_controller("koordynator-b", "02:00:00:b2:22:0b")
    a.fake.handle("adopt", {"eui": EUI})
    a.fake.table[EUI]["batt_mv"] = "2900"
    ea, eb = await add_entry(a), await add_entry(b)
    ca, cb = ea.runtime_data, eb.runtime_data
    assert ca.synced and cb.synced
    assert set(ca.nodes) == {EUI} and cb.nodes == {}
    a.fake.checkin(EUI, batt_mv=2950, rssi=-61)
    await hass.async_block_till_done()
    assert ca.nodes[EUI]["batt_mv"] == "2950"
    assert cb.nodes == {}
    # an event with the other controller's device_id never reaches the first one
    seq_b = cb.last_seq
    b.fake.event("checkin", EUI, batt_mv=1)
    await hass.async_block_till_done()
    assert ca.nodes[EUI]["batt_mv"] == "2950" and cb.last_seq > seq_b and cb.nodes == {}
    # calls go to the right controller
    await ca.async_call("led", eui=EUI, mask=8, ms=500)
    assert a.fake.calls[-1][0] == "led" and all(c[0] == "sync" for c in b.fake.calls)


async def test_renamed_esphome_device(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    assert coord.transport.prefix == "koordynator_bwry22"
    controller.fake.handle("adopt", {"eui": EUI})
    controller.set_available(False)
    controller.rename("kuchnia-most")
    await hass.async_block_till_done()
    controller.set_available(True)
    coord.transport._poll()
    await hass.async_block_till_done()
    assert coord.transport.prefix == "kuchnia_most"
    assert coord.connected and coord.synced and EUI in coord.nodes
    await coord.async_call("led", eui=EUI, mask=1, ms=100)
    assert controller.fake.calls[-1][0] == "led"


async def test_availability_from_runtime_data(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    assert coord.connected
    controller.set_available(False)
    coord.transport._poll()
    assert not coord.connected and not coord.available
    controller.set_available(True)
    coord.transport._poll()
    await hass.async_block_till_done()
    assert coord.connected and coord.synced
    # a controller without bridge actions is not "connected"
    controller.unregister()
    await hass.async_block_till_done()
    assert not coord.connected
