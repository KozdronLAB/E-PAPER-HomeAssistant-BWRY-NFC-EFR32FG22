# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 7.1: Repairs - each issue appears on its cause and disappears by itself (requirement "Repairs koordynatora")."""
from __future__ import annotations

from datetime import timedelta

from homeassistant.components.repairs import repairs_flow_manager
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.helpers import device_registry as dr, issue_registry as ir
from homeassistant.setup import async_setup_component
from homeassistant.util import dt as dt_util
from pytest_homeassistant_custom_component.common import async_fire_time_changed

from custom_components.bwry22 import bridge

EUI = "28dba7fffefc9366"
EUI2 = "0123456789abcdef"


def _issue(hass: HomeAssistant, issue_id: str) -> ir.IssueEntry | None:
    return ir.async_get(hass).async_get_issue("bwry22", issue_id)


def _later(hass: HomeAssistant, seconds: float) -> None:
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(seconds=seconds))


async def test_table_full_appears_and_clears(hass: HomeAssistant, make_controller, add_entry) -> None:
    ctrl = make_controller(max_nodes=1)
    ctrl.fake.handle("adopt", {"eui": EUI})
    entry = await add_entry(ctrl)
    issue = _issue(hass, f"table_full_{entry.entry_id}")
    assert issue is not None and issue.translation_placeholders["max_nodes"] == "1"
    await entry.runtime_data.async_remove(EUI)
    await hass.async_block_till_done()
    assert _issue(hass, f"table_full_{entry.entry_id}") is None


async def test_no_events_appears_and_clears(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    controller.fake.mute = True  # actions work, events never arrive
    coord.async_request_sync()
    await hass.async_block_till_done()
    assert _issue(hass, f"no_events_{entry.entry_id}") is None  # not before 30 s
    _later(hass, bridge.SYNC_TIMEOUT + 1)
    await hass.async_block_till_done()
    issue = _issue(hass, f"no_events_{entry.entry_id}")
    assert issue is not None and issue.severity is ir.IssueSeverity.ERROR and not issue.is_fixable
    controller.fake.mute = False
    _later(hass, 2 * bridge.SYNC_TIMEOUT + 2)  # the retry after the timeout succeeds now
    await hass.async_block_till_done()
    assert coord.synced and _issue(hass, f"no_events_{entry.entry_id}") is None


async def test_controller_offline_after_10_min_and_back(hass: HomeAssistant, controller, entry) -> None:
    coord = entry.runtime_data
    controller.set_available(False)
    controller.unregister()
    await hass.async_block_till_done()
    assert not coord.connected
    _later(hass, 9 * 60)
    await hass.async_block_till_done()
    assert _issue(hass, f"controller_offline_{entry.entry_id}") is None  # 9 min: not yet
    _later(hass, 10 * 60 + 5)
    await hass.async_block_till_done()
    issue = _issue(hass, f"controller_offline_{entry.entry_id}")
    assert issue is not None and issue.translation_placeholders["minutes"] == "10"
    controller.set_available(True)
    controller.register()  # service registration -> poll -> connected -> sync
    await hass.async_block_till_done()
    assert coord.synced
    assert _issue(hass, f"controller_offline_{entry.entry_id}") is None


async def test_short_outage_raises_nothing(hass: HomeAssistant, controller, entry) -> None:
    controller.set_available(False)
    controller.unregister()
    await hass.async_block_till_done()
    _later(hass, 60)
    controller.set_available(True)
    controller.register()
    await hass.async_block_till_done()
    _later(hass, 15 * 60)
    await hass.async_block_till_done()
    assert _issue(hass, f"controller_offline_{entry.entry_id}") is None
    assert _issue(hass, f"no_events_{entry.entry_id}") is None


async def test_incompatible_proto_appears_and_clears(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.proto = 2
    entry.runtime_data.async_request_sync()
    await hass.async_block_till_done()
    assert _issue(hass, f"incompatible_proto_{entry.entry_id}") is not None
    controller.fake.proto = 1
    entry.runtime_data.async_request_sync(force=True)
    await hass.async_block_till_done()
    assert _issue(hass, f"incompatible_proto_{entry.entry_id}") is None


async def _orphan(hass: HomeAssistant, controller, entry) -> str:
    coord = entry.runtime_data
    await coord.async_adopt(EUI, "Kuchnia")
    del controller.fake.table[EUI]
    coord.async_request_sync()
    await hass.async_block_till_done()
    issue_id = f"orphan_{entry.entry_id}_{EUI}"
    issue = _issue(hass, issue_id)
    assert issue is not None and issue.is_fixable
    assert await async_setup_component(hass, "repairs", {})
    return issue_id


async def _start_fix(hass: HomeAssistant, issue_id: str, choice: str) -> dict:
    mgr = repairs_flow_manager(hass)
    res = await mgr.async_init("bwry22", context={"issue_id": issue_id})
    assert res["type"] is FlowResultType.MENU and set(res["menu_options"]) == {"readd", "remove"}
    res = await mgr.async_configure(res["flow_id"], {"next_step_id": choice})
    assert res["type"] is FlowResultType.FORM and res["step_id"] == choice
    return res


async def test_orphan_fix_flow_readd(hass: HomeAssistant, controller, entry) -> None:
    issue_id = await _orphan(hass, controller, entry)
    res = await _start_fix(hass, issue_id, "readd")
    res = await repairs_flow_manager(hass).async_configure(res["flow_id"], {})
    assert res["type"] is FlowResultType.CREATE_ENTRY
    await hass.async_block_till_done()
    assert EUI in controller.fake.table and EUI in entry.runtime_data.nodes
    assert _issue(hass, issue_id) is None


async def test_orphan_fix_flow_readd_error_keeps_issue(hass: HomeAssistant, controller, entry) -> None:
    issue_id = await _orphan(hass, controller, entry)
    controller.fake.max_nodes = 0
    res = await _start_fix(hass, issue_id, "readd")
    res = await repairs_flow_manager(hass).async_configure(res["flow_id"], {})
    assert res["type"] is FlowResultType.FORM and res["errors"] == {"base": "table_full"}
    assert _issue(hass, issue_id) is not None


async def test_orphan_fix_flow_remove(hass: HomeAssistant, controller, entry) -> None:
    issue_id = await _orphan(hass, controller, entry)
    dev_id = entry.runtime_data.node_devices()[EUI].id
    res = await _start_fix(hass, issue_id, "remove")
    res = await repairs_flow_manager(hass).async_configure(res["flow_id"], {})
    assert res["type"] is FlowResultType.CREATE_ENTRY
    await hass.async_block_till_done()
    assert dr.async_get(hass).async_get(dev_id) is None
    assert not entry.runtime_data.store.has_node(EUI)
    assert _issue(hass, issue_id) is None


async def test_entry_removal_drops_issues(hass: HomeAssistant, controller, entry) -> None:
    await _orphan(hass, controller, entry)
    assert await hass.config_entries.async_remove(entry.entry_id)
    await hass.async_block_till_done()
    assert not [i for (d, i) in ir.async_get(hass).issues if d == "bwry22"]
