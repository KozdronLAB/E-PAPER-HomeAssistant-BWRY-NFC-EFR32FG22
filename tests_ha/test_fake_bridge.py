# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 1.2: FakeBridge behaves like the contract tables in docs/deweloper/kontrakt-mostu.md."""
from __future__ import annotations

import base64
import zlib

from homeassistant.core import Event, HomeAssistant, callback

from custom_components.bwry22.const import CONFIRMATIONS, ERRORS, EVENTS

EUI = "28dba7fffefc9366"


async def _call(hass: HomeAssistant, ctrl, action: str, **data) -> list[tuple[str, dict]]:
    got: list[tuple[str, dict]] = []

    @callback
    def cb(ev: Event) -> None:
        got.append((ev.event_type.removeprefix("esphome.bwry22_"), dict(ev.data)))

    unsubs = [hass.bus.async_listen(f"esphome.bwry22_{e}", cb) for e in EVENTS]
    await hass.services.async_call("esphome", f"{ctrl.prefix}_bwry22_{action}", data, blocking=True)
    await hass.async_block_till_done()
    for u in unsubs:
        u()
    return got


def _check_shape(name: str, data: dict, ctrl) -> None:
    assert data["device_id"] == ctrl.device_id
    assert data["proto"] == "1"
    assert set(data) == {"device_id", "proto", "seq", "eui", *EVENTS[name]}, name
    assert all(isinstance(v, str) for v in data.values())


async def test_adopt_remove_and_events(hass: HomeAssistant, controller) -> None:
    got = await _call(hass, controller, "adopt", eui="28:DB:A7:FF:FE:FC:93:66")
    assert got[0][0] == "adopted" and got[0][1]["eui"] == EUI and got[0][1]["new"] == "1"
    _check_shape("adopted", got[0][1], controller)
    got = await _call(hass, controller, "adopt", eui=EUI)
    assert got[0][1]["new"] == "0"
    got = await _call(hass, controller, "remove", eui=EUI)
    assert got[0][0] == "removed"
    _check_shape("removed", got[0][1], controller)
    got = await _call(hass, controller, "remove", eui=EUI)
    assert got[0][0] == "error" and got[0][1]["reason"] == "unknown_eui" and got[0][1]["cmd"] == "remove"


async def test_sync_series_and_seq(hass: HomeAssistant, controller) -> None:
    for e in ("0000000000000001", "0000000000000002"):
        controller.fake.handle("adopt", {"eui": e})
    got = await _call(hass, controller, "sync", nonce=7)
    assert [n for n, _ in got] == ["node", "node", "sync_done"]
    for n, d in got:
        _check_shape(n, d, controller)
    done = got[-1][1]
    assert done["nonce"] == "7" and done["count"] == "2" and done["max_nodes"] == "128"
    seqs = [int(d["seq"]) for _, d in got]
    assert seqs == list(range(seqs[0], seqs[0] + 3))
    controller.fake.restart()
    got = await _call(hass, controller, "sync", nonce=8)
    assert got[0][1]["seq"] == "1"


async def test_error_codes_follow_contract(hass: HomeAssistant, controller) -> None:
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    cases = [
        ("adopt", {"eui": "123"}, "bad_eui"),
        ("adopt", {"eui": "0000000000000000"}, "bad_eui"),
        ("set_node", {"eui": EUI, "interval": 2, "image": -1, "auto_update": -1}, "interval_range"),
        ("set_node", {"eui": EUI, "interval": 0, "image": 2, "auto_update": -1}, "value_range"),
        ("led", {"eui": EUI, "mask": 16, "ms": 100}, "mask_range"),
        ("led", {"eui": EUI, "mask": 1, "ms": 0}, "ms_range"),
        ("set_nfc", {"eui": EUI, "mode": 4, "url": "", "state": "", "min_interval": 0}, "mode_range"),
        ("set_nfc", {"eui": EUI, "mode": 1, "url": "", "state": "", "min_interval": 10}, "interval_range"),
        ("set_nfc", {"eui": EUI, "mode": 1, "url": "", "state": "", "min_interval": 0}, "nfc_unsupported"),
        ("set_tap", {"eui": EUI, "enable": 1, "feedback": -1}, "tap_unsupported"),
        ("put_frame", {"eui": EUI, "crc": "xyz", "offset": 0, "data": ""}, "bad_crc"),
        ("put_frame", {"eui": EUI, "crc": "00000000", "offset": 0, "data": "!!"}, "bad_data"),
        ("fw_install", {"eui": EUI, "force": 0}, "fw_unsupported"),
        ("pairing", {"enable": 3}, "value_range"),
        ("remove", {"eui": "0000000000000005"}, "unknown_eui"),
    ]
    for action, data, reason in cases:
        got = await _call(hass, controller, action, **data)
        assert len(got) == 1, (action, got)
        name, d = got[0]
        assert name == "error" and d["reason"] == reason and d["cmd"] == action, (action, d)
        assert reason in ERRORS
        _check_shape("error", d, controller)


async def test_confirmations_follow_contract(hass: HomeAssistant, controller) -> None:
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    f.table[EUI].update(fw="8", ota="1", nfc_caps="1")
    frame = bytes(5512)
    crc = f"{zlib.crc32(frame) & 0xFFFFFFFF:08x}"
    calls = {
        "set_node": {"eui": EUI, "interval": 120, "image": 1, "auto_update": -1},
        "led": {"eui": EUI, "mask": 3, "ms": 1000},
        "set_nfc": {"eui": EUI, "mode": 3, "url": "https://example.com", "state": "", "min_interval": 0},
        "set_tap": {"eui": EUI, "enable": 1, "feedback": 1},
        "put_frame": {"eui": EUI, "crc": crc, "offset": 0, "data": base64.b64encode(frame).decode()},
        "fw_install": {"eui": EUI, "force": 1},
        "pairing": {"enable": 1},
    }
    for action, data in calls.items():
        got = await _call(hass, controller, action, **data)
        ev, cmd = CONFIRMATIONS[action]
        assert got[0][0] == ev, (action, got)
        if cmd:
            assert got[0][1]["cmd"] == cmd
        _check_shape(ev, got[0][1], controller)


async def test_table_full_and_pool_full(hass: HomeAssistant, make_controller) -> None:
    ctrl = make_controller(max_nodes=1, buffers=1)
    ctrl.fake.handle("adopt", {"eui": EUI})
    got = await _call(hass, ctrl, "adopt", eui="0000000000000002")
    assert got[0][1]["reason"] == "table_full"
    got = await _call(hass, ctrl, "sync", nonce=1)
    assert got[-1][1]["table_full"] == "1"
    ctrl.fake.max_nodes = 2
    ctrl.fake.handle("adopt", {"eui": "0000000000000002"})
    frame = bytes(5512)
    crc = f"{zlib.crc32(frame) & 0xFFFFFFFF:08x}"
    data = base64.b64encode(frame).decode()
    got = await _call(hass, ctrl, "put_frame", eui=EUI, crc=crc, offset=0, data=data)
    assert got[0][0] == "frame"
    got = await _call(hass, ctrl, "put_frame", eui="0000000000000002", crc=crc, offset=0, data=data)
    assert got[0][1]["reason"] == "pool_full"


async def test_modes_and_lost_events(hass: HomeAssistant, make_controller) -> None:
    slots = make_controller("sloty", "02:00:00:b2:22:09", mode="slots")
    assert not hass.services.has_service("esphome", "sloty_bwry22_sync")
    export = make_controller("eksport", "02:00:00:b2:22:0a", mode="slots_export")
    assert hass.services.has_service("esphome", "eksport_bwry22_slot_export")
    assert not hass.services.has_service("esphome", "eksport_bwry22_sync")
    export.fake.slots = [{"eui": EUI, "slot": "1", "name": "Kuchnia", "line1": "a", "line2": "", "line3": "",
                          "accent": "red", "interval": "60", "nfc_mode": "0", "nfc_url": "", "nfc_state": "",
                          "tap": "0", "auto_update": "0", "source": "text", "url": "", "period": "0"}]
    got = await _call(hass, export, "slot_export")
    assert [n for n, _ in got] == ["slot", "slot_export_done"]
    _check_shape("slot", got[0][1], export)
    bridge = make_controller()
    bridge.fake.drop = {"pairing"}
    got = await _call(hass, bridge, "pairing", enable=1)
    assert got == [] and bridge.fake.dropped == 1 and bridge.fake.seq == 1
    assert slots.fake.calls == []
