# SPDX-License-Identifier: GPL-3.0-or-later
"""Constants of the BWRY 2.2 HA integration, including the bridge contract `proto: 1`.

The contract tables (actions, event fields, error codes) mirror `docs/deweloper/kontrakt-mostu.md` and
`components/bwry22/bwry22_bridge_proto.h`; `tests_ha/test_contract.py` compares them.
"""
from __future__ import annotations

from typing import Final

DOMAIN: Final = "bwry22"
ESPHOME_DOMAIN: Final = "esphome"
MANUFACTURER: Final = "KozdronLAB"
MODEL_NODE: Final = "Wyświetlacz e-paper"
MODEL_CONTROLLER: Final = "Koordynator BWRY 2.2 HA (most)"

CONF_ESPHOME_ENTRY: Final = "esphome_entry_id"
CONF_EUI: Final = "eui"
CONF_NAME: Final = "name"
CONF_SLOT_EXPORT: Final = "slot_export"  # entry data until setup moves it to the store

DOCS_URL: Final = "https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22"
MIGRATION_DOC_URL: Final = f"{DOCS_URL}/blob/main/docs/uzytkownik/migracja-most.md"

# ---------------------------------------------------------------- contract proto: 1
PROTO: Final = 1
EVENT_PREFIX: Final = "esphome.bwry22_"
ACTION_PREFIX: Final = "bwry22_"  # HA service: esphome.<device>_bwry22_<action>
COMMON_FIELDS: Final = ("proto", "seq", "eui")

# action -> argument names (registration order of the controller)
ACTIONS: Final[dict[str, tuple[str, ...]]] = {
    "adopt": ("eui",),
    "remove": ("eui",),
    "set_node": ("eui", "interval", "image", "auto_update"),
    "led": ("eui", "mask", "ms"),
    "set_nfc": ("eui", "mode", "url", "state", "min_interval"),
    "set_tap": ("eui", "enable", "feedback"),
    "put_frame": ("eui", "crc", "offset", "data"),
    "fw_install": ("eui", "force"),
    "pairing": ("enable",),
    "sync": ("nonce",),
}
# slot mode only (slot_export: true); not part of the bridge action list
ACTION_SLOT_EXPORT: Final = "slot_export"

# event -> fields besides COMMON_FIELDS
# content sources of a display (select options, slot export `source`) and the refresh period limit (minutes)
CONTENT_SOURCES: Final = ("text", "dashboard", "picture")
PERIOD_MAX: Final = 1440

# controller entities of version 0.1.0 that duplicated the native ESPHome bridge entities: (platform, key); their
# registry entries are removed when an entry starts (public-release-sales decision 4)
REMOVED_CONTROLLER_KEYS: Final = (("switch", "pairing"), ("sensor", "displays"), ("sensor", "buffers_used"),
                                  ("sensor", "events_dropped"), ("sensor", "fw_release"),
                                  ("binary_sensor", "table_full"))

EVENTS: Final[dict[str, tuple[str, ...]]] = {
    "checkin": ("batt_mv", "temp_c", "rssi", "lqi", "crc", "fw", "ota", "interval", "nfc_caps", "nfc_crc",
                "tap_count", "img"),
    "discovered": ("fw", "rssi"),
    "adopted": ("gen", "new", "origin_slot"),
    "removed": ("gen", "origin_slot"),
    "updated": ("gen", "changed", "cmd"),
    "queued": ("cmd",),
    "pairing": ("enable",),
    "frame": ("crc", "ms"),
    "done": ("crc", "result"),
    "nfc_done": ("crc", "result", "blocks", "detail"),
    "tap": ("kind", "count"),
    "ota": ("state", "pct", "version"),
    "error": ("cmd", "reason"),
    "node": ("batt_mv", "temp_c", "rssi", "lqi", "crc", "fw", "ota", "interval", "nfc_caps", "nfc_crc",
             "tap_count", "img", "last_seen_s", "flags", "origin_slot", "pending"),
    "sync_done": ("nonce", "gen", "count", "max_nodes", "buffers", "buffers_used", "dropped", "caps", "fw_release",
                  "table_full"),
    "slot": ("slot", "name", "line1", "line2", "line3", "accent", "interval", "nfc_mode", "nfc_url", "nfc_state",
             "tap", "auto_update", "source", "url", "period"),
    "slot_export_done": ("count",),
}

ERRORS: Final = (
    "bad_eui", "unknown_eui", "table_full", "budget", "interval_range", "value_range", "mask_range", "ms_range",
    "mode_range", "nfc_size", "nfc_unsupported", "tap_unsupported", "bad_crc", "crc_mismatch", "pool_full", "offset",
    "bad_data", "frame_timeout", "image_disabled", "fw_none", "fw_unsupported", "fw_blocked", "fw_busy", "fw_current",
)

# action -> (confirmation event, required `cmd` field of that event or None)
CONFIRMATIONS: Final[dict[str, tuple[str, str | None]]] = {
    "adopt": ("adopted", None),
    "remove": ("removed", None),
    "set_node": ("updated", "set_node"),
    "led": ("queued", "led"),
    "set_nfc": ("queued", "set_nfc"),
    "set_tap": ("updated", "set_tap"),
    "put_frame": ("frame", None),
    "fw_install": ("queued", "fw_install"),
    "pairing": ("pairing", None),
}

# integration-side failure reasons (translated like the contract error codes)
ERR_NOT_CONNECTED: Final = "not_connected"
ERR_NO_RESPONSE: Final = "no_response"
ERR_INCOMPATIBLE: Final = "incompatible_proto"

INTERVAL_MIN: Final = 5
INTERVAL_MAX: Final = 3600
FRAME_BYTES: Final = 5512

# ---------------------------------------------------------------- timing (seconds)
CALL_TIMEOUT: Final = 10.0  # waiting for the confirmation/error event of an action
SYNC_TIMEOUT: Final = 30.0  # waiting for sync_done
POLL_INTERVAL: Final = 5.0  # availability / service prefix check of the ESPHome entry

STORAGE_VERSION: Final = 1
STORAGE_KEY: Final = "bwry22.{}"  # entry_id

PLATFORMS: Final = [
    "binary_sensor", "button", "event", "image", "light", "number", "select", "sensor", "switch", "text",
    "update",
]

ISSUE_TABLE_FULL: Final = "table_full_{}"  # entry_id
ISSUE_INCOMPATIBLE: Final = "incompatible_proto_{}"  # entry_id
ISSUE_ORPHAN: Final = "orphan_{}_{}"  # entry_id, eui
ISSUE_NO_EVENTS: Final = "no_events_{}"  # entry_id
ISSUE_OFFLINE: Final = "controller_offline_{}"  # entry_id
OFFLINE_REPAIR_DELAY: Final = 600.0  # seconds without connection before the "controller offline" repair

SIGNAL_UPDATE: Final = "bwry22_update_{}"  # entry_id

EVENT_BUS: Final = "bwry22_event"  # HA bus event of display actions (device triggers)
TRIGGER_TAPPED: Final = "nfc_tapped"
