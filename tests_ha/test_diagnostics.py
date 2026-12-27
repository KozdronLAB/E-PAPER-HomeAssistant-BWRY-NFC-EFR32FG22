# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 7.2: diagnostics of the entry and of a display; secrets from a fake configuration never appear."""
from __future__ import annotations

import json

from homeassistant.core import HomeAssistant
from homeassistant.setup import async_setup_component
from pytest_homeassistant_custom_component.common import MockConfigEntry
from pytest_homeassistant_custom_component.components.diagnostics import (
    get_diagnostics_for_config_entry,
    get_diagnostics_for_device,
)

from custom_components.bwry22.diagnostics import redact_url

EUI = "28dba7fffefc9366"
SECRETS = ("hunter2", "abc123tokenvalue", "prywatny-adres-xyz", "tajny-stan-nfc", "klucz-api-0815",
           "eksport-url-sekret", "eksport-stan-sekret", "fragment-sekret")


async def _setup(hass: HomeAssistant, controller) -> MockConfigEntry:
    entry = MockConfigEntry(domain="bwry22", title=controller.name, unique_id=controller.entry.unique_id,
                            data={"esphome_entry_id": controller.entry.entry_id, "api_key": "klucz-api-0815"})
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()
    coord = entry.runtime_data
    controller.fake.handle("adopt", {"eui": EUI})
    await hass.async_block_till_done()
    coord.store.update_node(EUI, name="Kuchnia", content={
        "source": "text",
        "url": "http://admin:hunter2@ha.local:10000/kuchnia?viewport=212x104&token=abc123tokenvalue#fragment-sekret"},
        nfc={"mode": 3, "url": "https://example.org/prywatny-adres-xyz", "state": "tajny-stan-nfc"})
    coord.store.set_slot_export({"1": {"eui": EUI, "name": "Kuchnia", "line1": "Kuchnia",
                                       "nfc_url": "https://example.org/eksport-url-sekret",
                                       "nfc_state": "eksport-stan-sekret"}})
    controller.fake.checkin(EUI, batt_mv=2950, rssi=-61)
    await hass.async_block_till_done()
    return entry


async def test_entry_diagnostics_redacted(hass: HomeAssistant, hass_client, controller) -> None:
    entry = await _setup(hass, controller)
    diag = await get_diagnostics_for_config_entry(hass, hass_client, entry)
    dump = json.dumps(diag, ensure_ascii=False)
    for secret in SECRETS:
        assert secret not in dump, secret
    assert "**REDACTED**" in dump
    # useful content stays
    assert diag["state"]["synced"] is True and diag["coordinator"]["max_nodes"] == "128"
    disp = {d["eui"]: d for d in diag["displays"]}[EUI]
    assert disp["table"]["batt_mv"] == "2950" and disp["checkins_since_start"] == 1
    assert disp["settings"]["content"]["url"].startswith("http://**REDACTED**@ha.local:10000/kuchnia?viewport=212x104")
    assert disp["settings"]["nfc"]["mode"] == 3
    assert diag["slot_export"]["1"]["line1"] == "Kuchnia"
    assert any(e["event"] == "checkin" for e in diag["recent_events"])


async def test_device_diagnostics_redacted(hass: HomeAssistant, hass_client, controller) -> None:
    entry = await _setup(hass, controller)
    dev = entry.runtime_data.node_devices()[EUI]
    assert dev.config_entry_id == entry.entry_id
    # the device helper does not wait for the lazy platform registration of the diagnostics component
    assert await async_setup_component(hass, "diagnostics", {})
    await hass.async_block_till_done()
    diag = await get_diagnostics_for_device(hass, hass_client, entry, dev)
    dump = json.dumps(diag, ensure_ascii=False)
    for secret in SECRETS:
        assert secret not in dump, secret
    assert diag["eui"] == EUI and diag["device"]["name"] == "E-paper FC9366"
    assert all(e["eui"] == EUI for e in diag["recent_events"])


def test_redact_url() -> None:
    assert redact_url("http://host:10000/a?viewport=212x104&format=png") == \
        "http://host:10000/a?viewport=212x104&format=png"
    assert "s3cr3t" not in redact_url("https://u:s3cr3t@h/p?access_token=s3cr3t&api_key=s3cr3t")
    assert redact_url("") == "" and redact_url(None) is None
