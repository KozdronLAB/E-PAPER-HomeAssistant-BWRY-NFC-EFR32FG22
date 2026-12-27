# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 3.2: controller device entities (state after sync_done, pairing switch)."""
from __future__ import annotations

from homeassistant.const import STATE_OFF, STATE_ON, STATE_UNAVAILABLE, EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers import device_registry as dr, entity_registry as er

MAC = "02:00:00:b2:22:01"


def _eid(hass: HomeAssistant, platform: str, key: str) -> str:
    eid = er.async_get(hass).async_get_entity_id(platform, "bwry22", f"{MAC}_{key}")
    assert eid, key
    return eid


async def test_state_after_sync_done(hass: HomeAssistant, make_controller, add_entry) -> None:
    ctrl = make_controller(buffers=4)
    for i in range(1, 4):
        ctrl.fake.handle("adopt", {"eui": f"000000000000000{i}"})
    ctrl_entry = await add_entry(ctrl)
    st = lambda key, p="sensor": hass.states.get(_eid(hass, p, key)).state  # noqa: E731
    assert st("max_displays") == "128" and st("buffers") == "4"
    assert st("bridge_connection", "binary_sensor") == STATE_ON
    # only what the ESPHome device of the controller does not show natively (public-release-sales 1.4)
    reg = er.async_get(hass)
    dev = dr.async_get(hass).async_get_device_by_identifier(("bwry22", f"controller_{MAC}"), ctrl_entry.entry_id)
    assert dev.via_device_id == ctrl.device_id and dev.name == "koordynator-bwry22"
    ours = {(e.domain, e.unique_id) for e in er.async_entries_for_device(reg, dev.id)}
    assert ours == {("sensor", f"{MAC}_max_displays"), ("sensor", f"{MAC}_buffers"),
                    ("binary_sensor", f"{MAC}_bridge_connection")}
    for key, platform in (("max_displays", "sensor"), ("buffers", "sensor"), ("bridge_connection", "binary_sensor")):
        ent = reg.async_get(_eid(hass, platform, key))
        assert ent.entity_category is EntityCategory.DIAGNOSTIC and ent.translation_key == key, key


async def test_duplicates_of_010_are_removed(hass: HomeAssistant, make_controller, add_entry) -> None:
    """Registry entries of the 0.1.0 duplicates (pairing, displays, table full ...) disappear on setup."""
    from pytest_homeassistant_custom_component.common import MockConfigEntry

    from custom_components.bwry22.const import REMOVED_CONTROLLER_KEYS

    ctrl = make_controller()
    reg = er.async_get(hass)
    old = MockConfigEntry(domain="bwry22", unique_id=MAC, data={"esphome_entry_id": ctrl.entry.entry_id})
    old.add_to_hass(hass)
    for platform, key in REMOVED_CONTROLLER_KEYS:
        reg.async_get_or_create(platform, "bwry22", f"{MAC}_{key}", config_entry=old)
    assert await hass.config_entries.async_setup(old.entry_id)
    await hass.async_block_till_done()
    for platform, key in REMOVED_CONTROLLER_KEYS:
        assert reg.async_get_entity_id(platform, "bwry22", f"{MAC}_{key}") is None, key
    assert reg.async_get_entity_id("sensor", "bwry22", f"{MAC}_max_displays") is not None


async def test_table_full_and_offline(hass: HomeAssistant, make_controller, add_entry) -> None:
    ctrl = make_controller(max_nodes=1)
    ctrl.fake.handle("adopt", {"eui": "0000000000000001"})
    entry = await add_entry(ctrl)
    # table full: a Repairs issue (the binary sensor is the native ESPHome one)
    from homeassistant.helpers import issue_registry as ir

    from custom_components.bwry22.const import ISSUE_TABLE_FULL

    assert ir.async_get(hass).async_get_issue("bwry22", ISSUE_TABLE_FULL.format(entry.entry_id)) is not None
    ctrl.set_available(False)
    ctrl.unregister()
    await hass.async_block_till_done()
    assert hass.states.get(_eid(hass, "sensor", "max_displays")).state == STATE_UNAVAILABLE
    assert hass.states.get(_eid(hass, "binary_sensor", "bridge_connection")).state == STATE_OFF
