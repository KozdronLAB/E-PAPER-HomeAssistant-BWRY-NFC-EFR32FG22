# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 3.4: add a display by EUI from the entry options (requirement "Dodanie po EUI")."""
from __future__ import annotations

import pytest
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType

from custom_components.bwry22.config_flow import normalize_eui

EUI = "28dba7fffefc9366"


@pytest.mark.parametrize(("text", "expected"), [
    ("28dba7fffefc9366", EUI), ("28:DB:A7:FF:FE:FC:93:66", EUI), ("28-db-a7-ff-fe-fc-93-66", EUI),
    (" 28dba7ff fefc9366 ", EUI), ("28dba7fffefc936", None), ("28dba7fffefc93667", None),
    ("28dba7fffefc936g", None), ("0000000000000000", None), ("", None),
])
def test_normalize_eui(text: str, expected: str | None) -> None:
    assert normalize_eui(text) == expected


async def _options(hass: HomeAssistant, entry, data: dict):
    res = await hass.config_entries.options.async_init(entry.entry_id)
    assert res["type"] is FlowResultType.FORM and res["step_id"] == "init"
    return await hass.config_entries.options.async_configure(res["flow_id"], data)


async def test_bad_eui_15_digits(hass: HomeAssistant, controller, entry) -> None:
    res = await _options(hass, entry, {"eui": "28dba7fffefc936", "name": ""})
    assert res["type"] is FlowResultType.FORM and res["errors"] == {"eui": "bad_eui"}
    assert "adopt" not in [a for a, _ in controller.fake.calls]


async def test_add_by_eui(hass: HomeAssistant, controller, entry) -> None:
    res = await _options(hass, entry, {"eui": "28:DB:A7:FF:FE:FC:93:66", "name": "Biuro"})
    assert res["type"] is FlowResultType.CREATE_ENTRY
    await hass.async_block_till_done()
    assert ("adopt", {"eui": EUI}) in controller.fake.calls
    assert EUI in entry.runtime_data.nodes
    dev = entry.runtime_data.node_devices()[EUI]
    assert dev.name == "Biuro"


async def test_add_by_eui_errors(hass: HomeAssistant, make_controller, add_entry) -> None:
    ctrl = make_controller(max_nodes=0)
    entry = await add_entry(ctrl)
    res = await _options(hass, entry, {"eui": EUI, "name": ""})
    assert res["type"] is FlowResultType.FORM and res["errors"] == {"base": "table_full"}
    ctrl.set_available(False)
    ctrl.unregister()
    await hass.async_block_till_done()
    res = await _options(hass, entry, {"eui": EUI, "name": ""})
    assert res["errors"] == {"base": "not_connected"}
