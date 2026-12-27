# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 2.4: per-entry store survives an entry reload (and an HA restart through the storage file)."""
from __future__ import annotations

from homeassistant.core import HomeAssistant

from custom_components.bwry22.store import Bwry22Store

EUI = "28dba7fffefc9366"


async def test_store_roundtrip_after_reload(hass: HomeAssistant, controller, entry) -> None:
    st = entry.runtime_data.store
    assert st.node(EUI)["content"]["accent"] == "red"  # defaults
    st.update_node(EUI, name="Kuchnia", interval=300, content={"line1": "Zażółć", "accent": "yellow"},
                   led={"ms": 1500}, nfc={"mode": 3, "url": "https://example.com/x"}, tap=True)
    st.set_ignored("0000000000000009", True)
    st.set_slot_export({"1": {"eui": EUI, "name": "Kuchnia", "line1": "a"}})
    st.set_frame(EUI, "0badc0de", bytes(range(256)) * 2, b"\x89PNG")
    assert await hass.config_entries.async_reload(entry.entry_id)
    await hass.async_block_till_done()
    st2 = entry.runtime_data.store
    assert st2 is not st
    node = st2.node(EUI)
    assert node["name"] == "Kuchnia" and node["interval"] == 300 and node["tap"] is True
    assert node["content"]["line1"] == "Zażółć" and node["content"]["accent"] == "yellow"
    assert node["content"]["source"] == "text"  # untouched defaults still merged in
    assert node["led"] == {"ms": 1500} and node["nfc"]["mode"] == 3
    assert st2.ignored == ["0000000000000009"]
    assert st2.slot_export["1"]["name"] == "Kuchnia"
    assert st2.frame(EUI) == ("0badc0de", bytes(range(256)) * 2, b"\x89PNG")
    st2.set_ignored("0000000000000009", False)
    st2.remove_node(EUI)
    assert st2.frame(EUI) is None and not st2.has_node(EUI) and st2.ignored == []


async def test_store_is_per_entry_and_versioned(hass: HomeAssistant, hass_storage) -> None:
    a, b = Bwry22Store(hass, "a"), Bwry22Store(hass, "b")
    await a.async_load()
    await b.async_load()
    a.update_node(EUI, name="A")
    await a.async_flush()
    await b.async_flush()
    assert hass_storage["bwry22.a"]["version"] == 1
    assert hass_storage["bwry22.a"]["data"]["nodes"][EUI]["name"] == "A"
    assert hass_storage["bwry22.b"]["data"]["nodes"] == {}
    await a.async_remove()
    assert "bwry22.a" not in hass_storage
