# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 3.3: discovered display -> discovery flow -> confirm -> adopt -> device (requirement "Wykrywanie i dodawanie")."""
from __future__ import annotations

from homeassistant.config_entries import SOURCE_IGNORE, SOURCE_INTEGRATION_DISCOVERY
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.helpers import device_registry as dr, issue_registry as ir

EUI = "28dba7fffefc9366"


def _flows(hass: HomeAssistant) -> list[dict]:
    return [f for f in hass.config_entries.flow.async_progress_by_handler("bwry22")
            if f["context"]["source"] == SOURCE_INTEGRATION_DISCOVERY]


def _node_devices(hass: HomeAssistant, entry) -> list[dr.DeviceEntry]:
    return [d for d in dr.async_entries_for_config_entry(dr.async_get(hass), entry.entry_id)
            if ("bwry22", f"controller_{entry.unique_id}") not in d.identifiers]


async def test_new_display_in_pairing_mode(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.pairing = True
    controller.fake.discover(EUI, fw=8, rssi=-58)
    controller.fake.discover(EUI, fw=8, rssi=-57)  # repeated (60 s later): still one notification
    await hass.async_block_till_done()
    flows = _flows(hass)
    assert len(flows) == 1
    assert flows[0]["context"]["unique_id"] == EUI and flows[0]["step_id"] == "confirm"
    assert flows[0]["context"]["title_placeholders"] == {"eui": EUI}
    assert _node_devices(hass, entry) == []  # nothing before confirmation
    assert "adopt" not in [a for a, _ in controller.fake.calls]


async def test_confirm_adds_named_device(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.discover(EUI)
    await hass.async_block_till_done()
    flow = _flows(hass)[0]
    res = await hass.config_entries.flow.async_configure(flow["flow_id"], {"name": "Kuchnia"})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "display_added"
    await hass.async_block_till_done()
    actions = [(a, d) for a, d in controller.fake.calls if a in ("adopt", "set_node")]
    assert actions == [("adopt", {"eui": EUI}),
                       ("set_node", {"eui": EUI, "interval": 0, "image": 1, "auto_update": -1})]
    devs = _node_devices(hass, entry)
    assert len(devs) == 1 and devs[0].name == "Kuchnia" and (("bwry22", EUI) in devs[0].identifiers)
    ctrl_dev = dr.async_get(hass).async_get_device_by_identifier(("bwry22", f"controller_{entry.unique_id}"),
                                                                 entry.entry_id)
    assert devs[0].via_device_id == ctrl_dev.id and devs[0].model == "Wyświetlacz e-paper"
    assert EUI in entry.runtime_data.nodes
    assert entry.runtime_data.store.node(EUI)["name"] == "Kuchnia"
    assert _flows(hass) == []


async def test_table_full_on_adopt(hass: HomeAssistant, make_controller, add_entry) -> None:
    ctrl = make_controller(max_nodes=1)
    ctrl.fake.handle("adopt", {"eui": "0000000000000001"})
    entry = await add_entry(ctrl)
    ir.async_get(hass).async_delete("bwry22", f"table_full_{entry.entry_id}")  # only the adopt should raise it
    ctrl.fake.discover(EUI)
    await hass.async_block_till_done()
    res = await hass.config_entries.flow.async_configure(_flows(hass)[0]["flow_id"], {"name": "Salon"})
    assert res["type"] is FlowResultType.ABORT and res["reason"] == "table_full"
    assert ir.async_get(hass).async_get_issue("bwry22", f"table_full_{entry.entry_id}") is not None
    assert len(_node_devices(hass, entry)) == 1  # only the one already in the table


async def test_ignore_display(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.discover(EUI)
    await hass.async_block_till_done()
    flow = _flows(hass)[0]
    hass.config_entries.flow.async_abort(flow["flow_id"])
    res = await hass.config_entries.flow.async_init(
        "bwry22", context={"source": SOURCE_IGNORE}, data={"unique_id": EUI, "title": f"E-paper {EUI}"})
    assert res["type"] is FlowResultType.CREATE_ENTRY
    await hass.async_block_till_done()
    controller.fake.discover(EUI)
    await hass.async_block_till_done()
    assert _flows(hass) == []
    # undo ignoring: remove the ignore entry -> the next discovered shows the notification again
    ignored = [e for e in hass.config_entries.async_entries("bwry22", include_ignore=True)
               if e.source == SOURCE_IGNORE]
    await hass.config_entries.async_remove(ignored[0].entry_id)
    await hass.async_block_till_done()
    controller.fake.discover(EUI)
    await hass.async_block_till_done()
    assert len(_flows(hass)) == 1


async def test_adopted_elsewhere_closes_notification(hass: HomeAssistant, controller, entry) -> None:
    controller.fake.discover(EUI)
    await hass.async_block_till_done()
    assert len(_flows(hass)) == 1
    await entry.runtime_data.async_adopt(EUI)  # e.g. added by EUI in the options meanwhile
    await hass.async_block_till_done()
    assert _flows(hass) == []
    assert len(_node_devices(hass, entry)) == 1
