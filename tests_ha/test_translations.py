# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 7.3: translation completeness (requirement "Tłumaczenia").

- `translations/en.json` equals `strings.json`; `translations/pl.json` has exactly the same keys, non-empty texts and
  the same `{placeholders}` per text.
- Every `translation_key` the code uses (entities incl. disabled ones and their states, issues, exceptions, flow
  errors/aborts, fix flow, device trigger) has a text in both languages.
"""
from __future__ import annotations

import json
from pathlib import Path
import re

from homeassistant.core import HomeAssistant
from homeassistant.helpers import entity_registry as er

from custom_components.bwry22.const import TRIGGER_TAPPED

ROOT = Path(__file__).resolve().parents[1] / "custom_components" / "bwry22"
STRINGS = json.loads((ROOT / "strings.json").read_text(encoding="utf-8"))
LANGS = {lang: json.loads((ROOT / "translations" / f"{lang}.json").read_text(encoding="utf-8"))
         for lang in ("en", "pl")}
SOURCES = {p.name: p.read_text(encoding="utf-8") for p in ROOT.glob("*.py")}
EUI = "28dba7fffefc9366"
_PH = re.compile(r"\{(\w+)\}")


def _flat(d: dict, prefix: str = "") -> dict[str, str]:
    out: dict[str, str] = {}
    for k, v in d.items():
        path = f"{prefix}.{k}" if prefix else k
        if isinstance(v, dict):
            out.update(_flat(v, path))
        else:
            out[path] = v
    return out


def _has(path: str) -> None:
    for lang, tr in LANGS.items():
        node = tr
        for part in path.split("."):
            assert isinstance(node, dict) and part in node, f"{lang}: missing {path}"
            node = node[part]
        assert isinstance(node, (str, dict)) and node, f"{lang}: empty {path}"


def test_en_equals_strings() -> None:
    assert LANGS["en"] == STRINGS


def test_pl_same_keys_and_placeholders() -> None:
    en, pl = _flat(STRINGS), _flat(LANGS["pl"])
    assert sorted(set(en) ^ set(pl)) == []
    for path, text in en.items():
        assert isinstance(pl[path], str) and pl[path].strip(), path
        assert set(_PH.findall(text)) == set(_PH.findall(pl[path])), path


def _literals(pattern: str) -> set[str]:
    rx = re.compile(pattern)
    return {m for src in SOURCES.values() for m in rx.findall(src)}


def test_issues_exceptions_flows_triggers() -> None:
    keys = _literals(r'translation_key="(\w+)"')
    assert keys, "no translation_key literals found"
    for key in keys:
        assert key in STRINGS.get("issues", {}) or key in STRINGS.get("exceptions", {}), key
        _has(f"issues.{key}" if key in STRINGS.get("issues", {}) else f"exceptions.{key}")
    for reason in _literals(r'async_abort\(\s*reason="(\w+)"') | {"already_configured", "already_in_progress"}:
        _has(f"config.abort.{reason}")
    # form errors: literals plus every reason a failed adopt can map to (config_flow._flow_error, repairs)
    adopt_errors = {"table_full", "budget", "not_connected", "no_response", "unknown"}
    for err in _literals(r'errors\["base"\] = "(\w+)"') | adopt_errors | {"bad_eui"}:
        _has(f"config.error.{err}")
    for err in adopt_errors | {"not_connected"}:
        _has(f"options.error.{err}")
        _has(f"issues.orphan_device.fix_flow.error.{err}")
    _has("options.error.bad_eui")
    for step in ("user", "confirm", "slot_export"):
        _has(f"config.step.{step}.title")
    _has("config.create_entry.slot_export_saved")
    for key in ("controller_offline", "controller_not_bridge"):  # chosen at run time (bridge._on_offline_timeout)
        _has(f"issues.{key}.description")
    _has("options.step.init.title")
    for step in ("init", "readd", "remove"):
        _has(f"issues.orphan_device.fix_flow.step.{step}.title")
    for opt in _literals(r'menu_options=\[([^\]]+)\]'):
        for o in re.findall(r'"(\w+)"', opt):
            _has(f"issues.orphan_device.fix_flow.step.init.menu_options.{o}")
    _has(f"device_automation.trigger_type.{TRIGGER_TAPPED}")


async def test_every_entity_and_state_translated(hass: HomeAssistant, controller, add_entry) -> None:
    f = controller.fake
    f.handle("adopt", {"eui": EUI})
    f.table[EUI].update(fw="8", ota="1", nfc_caps="1")
    entry = await add_entry(controller)
    await hass.async_block_till_done()
    entities = er.async_entries_for_config_entry(er.async_get(hass), entry.entry_id)
    platforms = {e.domain for e in entities}
    # controller + display incl. NFC, tap, firmware entities (disabled ones are in the registry too)
    assert {"sensor", "binary_sensor", "switch", "select", "text", "number", "button", "light", "image", "event",
            "update"} <= platforms
    for ent in entities:
        assert ent.translation_key, ent.entity_id
        _has(f"entity.{ent.domain}.{ent.translation_key}.name")
        options = (ent.capabilities or {}).get("options")
        if options:  # select options and enum sensor states
            for opt in options:
                _has(f"entity.{ent.domain}.{ent.translation_key}.state.{opt}")
        for etype in (ent.capabilities or {}).get("event_types", []):
            _has(f"entity.event.{ent.translation_key}.state_attributes.event_type.state.{etype}")
