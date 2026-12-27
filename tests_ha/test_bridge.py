# SPDX-License-Identifier: GPL-3.0-or-later
"""Tasks 2.2 and 2.3: seq/sync handling of the coordinator and actions awaiting their confirmation."""
from __future__ import annotations

from datetime import timedelta

import pytest
from homeassistant.core import HomeAssistant
from homeassistant.helpers import issue_registry as ir
from homeassistant.util import dt as dt_util
from pytest_homeassistant_custom_component.common import async_fire_time_changed

from custom_components.bwry22 import bridge
from custom_components.bwry22.bridge import BridgeError

EUI = "28dba7fffefc9366"
EUI2 = "0000000000000002"


def _syncs(fake) -> list[dict]:
    return [d for a, d in fake.calls if a == "sync"]


# ------------------------------------------------------------------ 2.2
async def test_sync_on_start_builds_table(hass: HomeAssistant, controller, add_entry) -> None:
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    f.handle("adopt", {"eui": EUI2})
    f.table[EUI].update(batt_mv="2950", fw="8")
    entry = await add_entry(controller)
    coord = entry.runtime_data
    assert len(_syncs(f)) == 1 and coord.synced
    assert set(coord.nodes) == {EUI, EUI2} and coord.nodes[EUI]["batt_mv"] == "2950"
    assert coord.controller["count"] == "2" and coord.controller["max_nodes"] == "128"
    f.checkin(EUI, batt_mv=2800, rssi=-70)
    await hass.async_block_till_done()
    assert coord.nodes[EUI]["batt_mv"] == "2800" and coord.nodes[EUI]["rssi"] == "-70"
    assert len(_syncs(f)) == 1  # contiguous seq: no extra sync


async def test_gap_41_43_triggers_sync(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    await hass.async_block_till_done()
    coord.last_seq = f.seq = 40  # history: events up to 40 seen
    n = len(_syncs(f))
    f.checkin(EUI, batt_mv=2900)  # 41: contiguous
    await hass.async_block_till_done()
    assert len(_syncs(f)) == n and coord.last_seq == 41
    f.seq = 42  # event 42 lost by the controller
    f.table[EUI]["batt_mv"] = "2700"
    f.checkin(EUI, batt_mv=2700)  # 43 -> gap -> sync
    await hass.async_block_till_done()
    syncs = _syncs(f)
    assert len(syncs) == n + 1
    assert coord.synced and coord.nodes[EUI]["batt_mv"] == "2700"
    assert syncs[-1]["nonce"] != syncs[-2]["nonce"]
    assert coord.last_seq == f.seq  # the sync series itself is contiguous


async def test_restart_seq_from_1(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    await hass.async_block_till_done()
    n = len(_syncs(f))
    f.restart()
    f.checkin(EUI, batt_mv=2900)  # seq 1 < last
    await hass.async_block_till_done()
    assert len(_syncs(f)) == n + 1 and coord.synced and EUI in coord.nodes


async def test_lost_sync_done_retries(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    f.drop = {"sync_done"}
    coord.async_request_sync()
    await hass.async_block_till_done()
    first = _syncs(f)[-1]["nonce"]
    assert coord.sync_pending
    f.drop = set()
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(seconds=bridge.SYNC_TIMEOUT + 1))
    await hass.async_block_till_done()
    assert coord.sync_timeouts == 0 and coord.synced and not coord.sync_pending
    assert _syncs(f)[-1]["nonce"] != first


async def test_stale_sync_done_ignored(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    before = coord.sync_count
    f.event("sync_done", "", nonce=1, gen=0, count=5, max_nodes=128, buffers=4, buffers_used=0, dropped=0,
            caps="", fw_release=0, table_full=0)
    await hass.async_block_till_done()
    assert coord.sync_count == before and coord.controller["count"] == "0"


async def test_sync_after_reconnect(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    n = len(_syncs(f))
    controller.set_available(False)
    coord.transport._poll()
    controller.set_available(True)
    coord.transport._poll()
    await hass.async_block_till_done()
    assert len(_syncs(f)) == n + 1 and coord.synced


# ------------------------------------------------------------------ 2.3
async def test_call_confirmed(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.handle("adopt", {"eui": EUI})
    data = await entry.runtime_data.async_call("set_node", eui=EUI, interval=120, image=1, auto_update=-1)
    assert data["cmd"] == "set_node" and data["eui"] == EUI and data["changed"] == "1"


async def test_call_error_interval_range(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.handle("adopt", {"eui": EUI})
    with pytest.raises(BridgeError) as err:
        await entry.runtime_data.async_call("set_node", eui=EUI, interval=2, image=-1, auto_update=-1)
    assert err.value.reason == "interval_range" and err.value.cmd == "set_node"
    assert err.value.translation_key == "bridge_error"


async def test_call_without_response(hass: HomeAssistant, controller, entry, monkeypatch) -> None:
    monkeypatch.setattr(bridge, "CALL_TIMEOUT", 0.05)
    controller.fake.handle("adopt", {"eui": EUI})
    controller.fake.drop = {"queued"}
    with pytest.raises(BridgeError) as err:
        await entry.runtime_data.async_call("led", eui=EUI, mask=8, ms=500)
    assert err.value.reason == "no_response"
    assert entry.runtime_data._waiters == []


async def test_correlation_by_eui_and_cmd(hass: HomeAssistant, controller, entry) -> None:
    """An `updated` for set_tap or for another display does not confirm set_node."""
    coord = entry.runtime_data
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    f.handle("adopt", {"eui": EUI2})
    waiter = bridge._Waiter("set_node", EUI, "updated", "set_node", hass.loop.create_future())
    coord._waiters.append(waiter)
    f.event("updated", EUI, gen=1, changed=1, cmd="set_tap")
    f.event("updated", EUI2, gen=1, changed=1, cmd="set_node")
    f.event("error", EUI2, cmd="set_node", reason="interval_range")
    await hass.async_block_till_done()
    assert not waiter.future.done()
    f.event("updated", EUI, gen=2, changed=0, cmd="set_node")
    await hass.async_block_till_done()
    assert waiter.future.result()["changed"] == "0"
    coord._waiters.remove(waiter)


async def test_proto_2_blocks_commands(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    f.proto = 2
    coord.async_request_sync()
    await hass.async_block_till_done()
    assert coord.incompatible and not coord.available
    issue = ir.async_get(hass).async_get_issue("bwry22", f"incompatible_proto_{entry.entry_id}")
    assert issue is not None and issue.translation_placeholders["proto"] == "2"
    calls = len(f.calls)
    with pytest.raises(BridgeError) as err:
        await coord.async_call("led", eui=EUI, mask=8, ms=500)
    assert err.value.reason == "incompatible_proto" and len(f.calls) == calls
    # gaps do not trigger syncs while incompatible; a reconnection probes again
    f.event("checkin", EUI)
    await hass.async_block_till_done()
    assert len(f.calls) == calls
    f.proto = 1
    controller.set_available(False)
    coord.transport._poll()
    controller.set_available(True)
    coord.transport._poll()
    await hass.async_block_till_done()
    assert not coord.incompatible and coord.available
    assert ir.async_get(hass).async_get_issue("bwry22", f"incompatible_proto_{entry.entry_id}") is None


async def test_unknown_event_and_fields_ignored(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    await hass.async_block_till_done()
    f.checkin(EUI, batt_mv=2900)
    hass.bus.async_fire("esphome.bwry22_future_event", {"device_id": controller.device_id, "proto": "1",
                                                        "seq": "999", "eui": EUI})
    f.event("checkin", EUI, batt_mv=2800, new_field="x")
    await hass.async_block_till_done()
    assert coord.nodes[EUI]["batt_mv"] == "2800" and "new_field" not in coord.nodes[EUI]
