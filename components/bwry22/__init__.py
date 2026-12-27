# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 KozdronLAB
"""ESPHome external component `bwry22`: ESP32-C6 controller for BWRY 2.2 HA e-paper display nodes (KZL protocol v1).

The controller owns the IEEE 802.15.4 radio (fast-reply design from controller/ctrl_c6) and a SLOT POOL:
`max_nodes` slots (default 8, max 16), each an ESPHome sub-device "BWRY 2.2 HA <n>" with the complete per-node
entity set. Which node (EUI-64) sits in which slot is decided at run time from Home Assistant (switch
"Pairing mode", text "Add node EUI", per-slot button "Remove") and kept in the preferences (NVS). `nodes:` entries
are optional: they pre-seed a slot with an EUI and/or customise its entities. See controller/esphome/README.md.

NFC record (change nfc-dynamic-ndef, display fw >= 0x0006): every slot gets "NFC record" (HA tag / HA tag + state /
Custom URL / Keep), "NFC custom URL", "NFC state", "NFC min write interval", "NFC status" and "NFC writes"; the
controller builds the tag's NDEF image and the display writes it.
NFC tap (change nfc-tap-event, display fw >= 0x0008): every slot also gets the event "NFC tap" (event types `tap`,
`tap_late`), the switch "NFC tap" (taps on/off, sent to the display) and the switch "NFC tap feedback" (green LED
on a tap). `nfc: false` per slot or controller-wide drops these 9 entities and the 176-byte buffer, e.g. for
max_nodes 16. `nfc_tap_listen: false` disables the controller's tap listen windows (120 ms of every 800 ms at high
radio priority while a tap-capable display with taps on is assigned).

Node firmware update (docs/ota.md): `node_firmware: node_app_v0004.bwfw` embeds a signed release (both A/B slot
images, made by tools/fwsign.py) into the controller build; every slot then gets an `update` entity (installed =
fw_version from its check-ins, latest = embedded release, Install = offer it on the next check-in), a
"Firmware rollback" binary sensor and an optional `auto_update: true`.
"""

import struct
import zlib

import esphome.codegen as cg
from esphome.components import (
    binary_sensor,
    button,
    event,
    light,
    number,
    select,
    sensor,
    switch,
    text,
    text_sensor,
    time as time_,
    update,
)
from esphome.components.esp32 import (
    VARIANT_ESP32C5,
    VARIANT_ESP32C6,
    VARIANT_ESP32H2,
    add_idf_sdkconfig_option,
    include_builtin_idf_component,
    only_on_variant,
    request_software_coexistence,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_DEFAULT_TRANSITION_LENGTH,
    CONF_DEVICE_CLASS,
    CONF_DEVICE_ID,
    CONF_DEVICES,
    CONF_ESPHOME,
    CONF_ID,
    CONF_INITIAL_OPTION,
    CONF_INITIAL_VALUE,
    CONF_MODE,
    CONF_NAME,
    CONF_STATE_CLASS,
    CONF_TIME_ID,
    CONF_UNIT_OF_MEASUREMENT,
    DEVICE_CLASS_BATTERY,
    DEVICE_CLASS_PROBLEM,
    DEVICE_CLASS_SIGNAL_STRENGTH,
    DEVICE_CLASS_TEMPERATURE,
    DEVICE_CLASS_TIMESTAMP,
    DEVICE_CLASS_VOLTAGE,
    ENTITY_CATEGORY_CONFIG,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    STATE_CLASS_TOTAL_INCREASING,
    UNIT_CELSIUS,
    UNIT_DECIBEL_MILLIWATT,
    UNIT_PERCENT,
    UNIT_SECOND,
    UNIT_VOLT,
)
from esphome.core import CORE, ID, HexInt
from esphome.core.config import Device
import esphome.final_validate as fv
from esphome.helpers import sanitize, snake_case

CODEOWNERS = []
DEPENDENCIES = ["esp32"]
AUTO_LOAD = [
    "sensor",
    "binary_sensor",
    "number",
    "light",
    "button",
    "text",
    "text_sensor",
    "select",
    "switch",
    "update",
    "event",
]

bwry22_ns = cg.esphome_ns.namespace("bwry22")
Bwry22Controller = bwry22_ns.class_("Bwry22Controller", cg.Component)
Bwry22Node = bwry22_ns.class_("Bwry22Node", cg.Component)
NodeNumber = bwry22_ns.class_("NodeNumber", number.Number)
NodeText = bwry22_ns.class_("NodeText", text.Text)
NodeSelect = bwry22_ns.class_("NodeSelect", select.Select)
NodeButton = bwry22_ns.class_("NodeButton", button.Button)
NodeLedOutput = bwry22_ns.class_("NodeLedOutput", light.LightOutput)
NodeUpdate = bwry22_ns.class_("NodeUpdate", update.UpdateEntity)
PairingSwitch = bwry22_ns.class_("PairingSwitch", switch.Switch)
NodeSwitch = bwry22_ns.class_("NodeSwitch", switch.Switch)
AddNodeText = bwry22_ns.class_("AddNodeText", text.Text)
NfcSelect = bwry22_ns.class_("NfcSelect", select.Select)
NfcText = bwry22_ns.class_("NfcText", text.Text)
Bwry22Bridge = bwry22_ns.class_("Bwry22Bridge", cg.Component)
BridgePairingSwitch = bwry22_ns.class_("BridgePairingSwitch", switch.Switch)
Bwry22SlotExport = bwry22_ns.class_("Bwry22SlotExport", cg.Component)
# image pipeline (change ha-image-pipeline, option content_sources:)
Bwry22Content = bwry22_ns.class_("Bwry22Content", cg.Component)
ContentSelect = bwry22_ns.class_("ContentSelect", select.Select)
ContentText = bwry22_ns.class_("ContentText", text.Text)
ContentNumber = bwry22_ns.class_("ContentNumber", number.Number)
ContentSwitch = bwry22_ns.class_("ContentSwitch", switch.Switch)
ContentButton = bwry22_ns.class_("ContentButton", button.Button)

CONF_BWRY22_ID = "bwry22_id"
CONF_NODES = "nodes"
CONF_EUI = "eui"
CONF_SLOT = "slot"
CONF_MAX_NODES = "max_nodes"
CONF_PAIRING_TIMEOUT = "pairing_timeout"
CONF_LEGACY_ENTITY_NAMES = "legacy_entity_names"
CONF_CHANNEL = "channel"
CONF_PAN_ID = "pan_id"
CONF_TX_POWER = "tx_power"
CONF_COEX_RX_PRIORITY = "coex_rx_priority"
CONF_COEX_TXRX_PRIORITY = "coex_txrx_priority"
CONF_COEX_HUNT_PRIORITY = "coex_hunt_priority"
CONF_PAUSE_WITHOUT_WIFI = "pause_receiver_without_wifi"
CONF_IMAGE_TRANSFER = "image_transfer"
# internal (filled in by _expand_slots)
CONF_SUB_DEVICE = "sub_device"
CONF_LEGACY_PREFIX = "legacy_name_prefix"
CONF_RELATION = "relation"

# controller entities (main device)
CONF_PAIRING_MODE = "pairing_mode"
CONF_DISCOVERED_NODES = "discovered_nodes"
CONF_PAIRING_STATUS = "pairing_status"
CONF_LAST_RESET = "last_reset"
CONF_ADD_NODE = "add_node"

# per-slot entities
CONF_BATTERY_VOLTAGE = "battery_voltage"
CONF_BATTERY_LEVEL = "battery_level"
CONF_TEMPERATURE = "temperature"
CONF_RSSI = "rssi"
CONF_LAST_SEEN = "last_seen"
CONF_CHECKIN_COUNT = "checkin_count"
CONF_DISPLAY_UP_TO_DATE = "display_up_to_date"
CONF_INTERVAL = "interval"
CONF_LED_DURATION = "led_duration"
CONF_MIN_REFRESH_INTERVAL = "min_refresh_interval"
CONF_LED_RGB = "led_rgb"
CONF_LED_WHITE = "led_white"
CONF_REFRESH_DISPLAY = "refresh_display"
CONF_REMOVE = "remove"
CONF_IDENTIFY = "identify"
CONF_NODE_EUI = "node_eui"
CONF_LINE_1 = "line_1"
CONF_LINE_2 = "line_2"
CONF_LINE_3 = "line_3"
CONF_ACCENT_COLOR = "accent_color"
CONF_NODE_FIRMWARE = "node_firmware"
CONF_FIRMWARE_UPDATE = "firmware_update"
CONF_FIRMWARE_ROLLBACK = "firmware_rollback"
CONF_AUTO_UPDATE = "auto_update"
CONF_FW_DATA_ID = "node_firmware_data_id"
# NFC record (v1.2)
CONF_NFC = "nfc"
CONF_NFC_STATE_FORMAT = "nfc_state_format"
CONF_NFC_RECORD = "nfc_record"
CONF_NFC_CUSTOM_URL = "nfc_custom_url"
CONF_NFC_STATE = "nfc_state"
CONF_NFC_MIN_WRITE_INTERVAL = "nfc_min_write_interval"
CONF_NFC_STATUS = "nfc_status"
CONF_NFC_WRITES = "nfc_writes"
# NFC tap event (change nfc-tap-event)
CONF_NFC_TAP_EVENT = "nfc_tap_event"
CONF_NFC_TAP = "nfc_tap"
CONF_NFC_TAP_FEEDBACK = "nfc_tap_feedback"
CONF_NFC_TAP_LISTEN = "nfc_tap_listen"
NFC_TAP_EVENT_TYPES = ["tap", "tap_late"]

# ---- image pipeline (change ha-image-pipeline): per-slot content source Tekst / Dashboard / Grafika, downloads in a
# FreeRTOS task, PNG decoded straight to the panel frame. Off by default (no entities, generated code unchanged).
CONF_CONTENT_SOURCES = "content_sources"
CONF_FRAME_BUFFERS = "frame_buffers"
CONF_FETCH_TIMEOUT = "fetch_timeout"
CONF_INITIAL_URL = "initial_url"
CONF_CONTENT_SOURCE = "content_source"
CONF_DASHBOARD_URL = "dashboard_url"
CONF_DASHBOARD_INTERVAL = "dashboard_interval"
CONF_REFRESH_FROM_HOUR = "refresh_from_hour"
CONF_REFRESH_TO_HOUR = "refresh_to_hour"
CONF_SKIP_UNCHANGED = "skip_unchanged"
CONF_RENDER_DASHBOARD = "render_dashboard"
CONF_DASHBOARD_STATUS = "dashboard_status"
CONTENT_OPTIONS = ["Tekst", "Dashboard", "Grafika"]  # = bwry22_content::Source
CONTENT_URL_MAX = 255  # = the text of pakiety/bwry22-dashboard.yaml (same preference key and size)
# names exactly as in pakiety/bwry22-dashboard.yaml: slot 1 keeps its entity_ids and stored values (always without
# the legacy_entity_names prefix - the package never had one)
CONTENT_LABELS = {
    CONF_CONTENT_SOURCE: "Content source",
    CONF_DASHBOARD_URL: "Dashboard URL",
    CONF_DASHBOARD_INTERVAL: "Dashboard interval",
    CONF_REFRESH_FROM_HOUR: "Refresh from hour",
    CONF_REFRESH_TO_HOUR: "Refresh to hour",
    CONF_SKIP_UNCHANGED: "Skip unchanged",
    CONF_RENDER_DASHBOARD: "Render dashboard",
    CONF_DASHBOARD_STATUS: "Dashboard status",
}
# (C++ ContentNumberKind, min, max, initial, unit, icon)
CONTENT_NUMBERS = {
    CONF_DASHBOARD_INTERVAL: (0, 0, 1440, 15, "min", "mdi:timer-refresh-outline"),
    CONF_REFRESH_FROM_HOUR: (1, 0, 23, 0, "h", "mdi:clock-start"),
    CONF_REFRESH_TO_HOUR: (2, 0, 23, 0, "h", "mdi:clock-end"),
}
# ids of pakiety/bwry22-dashboard.yaml: the package and the pipeline must not run together
DASHBOARD_PACKAGE_IDS = ("bwry22_dash_img", "bwry22_dash_source", "bwry22_dash_url")

# ---- controller mode (change controller-bridge-mode): slot pool with entities (default) or bridge front
MODE_SLOTS = "slots"
MODE_BRIDGE = "bridge"
CONF_IMAGE_BUFFERS = "image_buffers"
CONF_EVENT_QUEUE = "event_queue"
CONF_BENCH_SIM = "bench_sim"
CONF_SIM_NODES = "nodes"
CONF_TAP_PERMILLE = "tap_permille"
CONF_SLOT_EXPORT = "slot_export"
CONF_BRIDGE_ID = "bridge_id"
# Bridge capacity: plan upper bound N = 256; the measured maximum (task 7.2, heap / NVS on the C6) replaces it
BRIDGE_MAX_NODES = 256
BRIDGE_DEFAULT_MAX_NODES = 128
# bridge-mode controller entities (design decision 7): fixed list, independent of max_nodes
CONF_NODE_COUNT = "node_count"
CONF_DISCOVERED_COUNT = "discovered_count"
CONF_FRAME_BUFFERS_USED = "frame_buffers_used"
CONF_HEAP_FREE = "heap_free"
CONF_HEAP_LARGEST_BLOCK = "heap_largest_block"
CONF_EVENTS_DROPPED = "events_dropped"
CONF_TABLE_GENERATION = "table_generation"
CONF_TABLE_FULL = "table_full"
CONF_NODE_FIRMWARE_RELEASE = "node_firmware_release"
BRIDGE_LABELS = {
    CONF_PAIRING_MODE: "Pairing mode",
    CONF_NODE_COUNT: "Nodes",
    CONF_DISCOVERED_COUNT: "Discovered nodes",
    CONF_FRAME_BUFFERS_USED: "Frame buffers used",
    CONF_HEAP_FREE: "Heap free",
    CONF_HEAP_LARGEST_BLOCK: "Heap largest block",
    CONF_EVENTS_DROPPED: "Events dropped",
    CONF_TABLE_GENERATION: "Table generation",
    CONF_TABLE_FULL: "Table full",
    CONF_NODE_FIRMWARE_RELEASE: "Node firmware release",
}
BRIDGE_SENSORS = {  # key: (C++ setter, icon, unit)
    CONF_NODE_COUNT: ("set_nodes_sensor", "mdi:tablet", None),
    CONF_DISCOVERED_COUNT: ("set_discovered_sensor", "mdi:radar", None),
    CONF_FRAME_BUFFERS_USED: ("set_buffers_sensor", "mdi:image-multiple-outline", None),
    CONF_HEAP_FREE: ("set_heap_free_sensor", "mdi:memory", "B"),
    CONF_HEAP_LARGEST_BLOCK: ("set_heap_block_sensor", "mdi:memory", "B"),
    CONF_EVENTS_DROPPED: ("set_dropped_sensor", "mdi:message-alert-outline", None),
    CONF_TABLE_GENERATION: ("set_generation_sensor", "mdi:counter", None),
}
# production radio settings: the bench generator must never run there
PRODUCTION_CHANNEL = 25
PRODUCTION_PAN_ID = 0x4B4C

TEXT_MAX = 48  # = BWRY22_TEXT_MAX in bwry22.h
MAX_NODES = 16  # = bwry22_slots::MAX_SLOTS
DEFAULT_MAX_NODES = 8
SLOT_NAME = "BWRY 2.2 HA {}"  # default sub-device name of slot n
ACCENT_OPTIONS = ["red", "yellow", "black"]
NFC_RECORD_OPTIONS = ["HA tag", "HA tag + state", "Custom URL", "Keep"]  # = bwry22_nfc::Mode
NFC_URL_MAX = 200  # = bwry22_nfc::URL_MAX
NFC_STATE_MAX = 64  # = bwry22_nfc::STATE_MAX
NFC_STATE_FORMATS = {"query": 0, "text_record": 1}  # = bwry22_nfc::StateFormat

# Per-slot entity names on the slot's sub-device, in HA order. Home Assistant shows them as
# "<device name> <label>", so they follow a rename of the device.
ENTITY_LABELS = {
    CONF_BATTERY_VOLTAGE: "Battery voltage",
    CONF_BATTERY_LEVEL: "Battery (estimate)",
    CONF_TEMPERATURE: "Temperature",
    CONF_RSSI: "RSSI",
    CONF_LAST_SEEN: "Last seen",
    CONF_CHECKIN_COUNT: "Check-ins",
    CONF_DISPLAY_UP_TO_DATE: "Display up to date",
    CONF_INTERVAL: "Interval",
    CONF_LED_DURATION: "LED duration",
    CONF_MIN_REFRESH_INTERVAL: "Min refresh interval",
    CONF_LED_RGB: "LED RGB",
    CONF_LED_WHITE: "LED white",
    CONF_REFRESH_DISPLAY: "Refresh display",
    CONF_LINE_1: "Line 1",
    CONF_LINE_2: "Line 2",
    CONF_LINE_3: "Line 3",
    CONF_ACCENT_COLOR: "Accent colour",
    CONF_REMOVE: "Remove",
    CONF_IDENTIFY: "Identify",
    CONF_NODE_EUI: "EUI",
}
# only with bwry22: node_firmware:
FIRMWARE_LABELS = {
    CONF_FIRMWARE_UPDATE: "Firmware",
    CONF_FIRMWARE_ROLLBACK: "Firmware rollback",
}
# only with nfc: true (default)
NFC_LABELS = {
    CONF_NFC_RECORD: "NFC record",
    CONF_NFC_CUSTOM_URL: "NFC custom URL",
    CONF_NFC_STATE: "NFC state",
    CONF_NFC_MIN_WRITE_INTERVAL: "NFC min write interval",
    CONF_NFC_STATUS: "NFC status",
    CONF_NFC_WRITES: "NFC writes",
    CONF_NFC_TAP_EVENT: "NFC tap",
    CONF_NFC_TAP: "NFC tap",
    CONF_NFC_TAP_FEEDBACK: "NFC tap feedback",
}
CONTROLLER_LABELS = {
    CONF_PAIRING_MODE: "Pairing mode",
    CONF_DISCOVERED_NODES: "Discovered nodes",
    CONF_PAIRING_STATUS: "Pairing status",
    CONF_ADD_NODE: "Add node EUI",
}
# entities whose state is persisted (legacy preference keys are passed for the migration)
PERSISTED = (
    CONF_INTERVAL,
    CONF_LED_DURATION,
    CONF_MIN_REFRESH_INTERVAL,
    CONF_LINE_1,
    CONF_LINE_2,
    CONF_LINE_3,
    CONF_ACCENT_COLOR,
)

# ieee802154_coex_event_t
COEX_PRIORITIES = {"high": 1, "middle": 2, "low": 3, "idle": 4}

# (kind index in C++, min, max, initial, unit, icon)
NUMBERS = {
    CONF_INTERVAL: (0, 5, 3600, 60, UNIT_SECOND, "mdi:timer-sync-outline"),
    CONF_LED_DURATION: (1, 100, 10000, 1000, "ms", "mdi:timer-outline"),
    CONF_MIN_REFRESH_INTERVAL: (2, 0, 3600, 60, UNIT_SECOND, "mdi:timer-lock-outline"),
    CONF_NFC_MIN_WRITE_INTERVAL: (3, 300, 86400, 1800, UNIT_SECOND, "mdi:nfc-variant"),
}
BUTTONS = {  # key: (C++ ButtonKind, icon, entity category)
    CONF_REFRESH_DISPLAY: (0, "mdi:refresh", None),
    CONF_REMOVE: (1, "mdi:link-off", ENTITY_CATEGORY_CONFIG),
    CONF_IDENTIFY: (2, "mdi:led-on", ENTITY_CATEGORY_CONFIG),
}


def validate_eui(value):
    """16 hex digits, MSB first as printed on the node (':' / '-' allowed) -> int."""
    s = str(value).strip().lower().replace(":", "").replace("-", "")
    if len(s) != 16 or any(c not in "0123456789abcdef" for c in s):
        raise cv.Invalid(
            f"EUI-64 must be 16 hex digits (MSB first, e.g. '0123456789abcdef'), got '{value}'"
        )
    if int(s, 16) == 0:
        raise cv.Invalid("EUI-64 0000000000000000 is not valid")
    return int(s, 16)


# ---- preference keys of the pre-slot-pool entity names (migration of stored texts / numbers / accent)
_FNV1_OFFSET = 0x811C9DC5
_FNV1_PRIME = 0x01000193


def _fnv1(values):
    h = _FNV1_OFFSET
    for v in values:
        h = (h * _FNV1_PRIME) & 0xFFFFFFFF
        h ^= v
    return h


def legacy_pref_keys(old_name):
    """Keys the entity named `old_name` on the main device used: raw-name key (ESPHome >= 2026.12 on ESP32) and the
    sanitized object_id key (older releases)."""
    if not old_name:
        return [0, 0]
    return [_fnv1(old_name.encode("utf-8")), _fnv1(map(ord, sanitize(snake_case(old_name))))]


def _number_schema(key):
    _, mn, mx, initial, unit, icon = NUMBERS[key]
    return number.number_schema(
        NodeNumber,
        icon=icon,
        entity_category=ENTITY_CATEGORY_CONFIG,
        unit_of_measurement=unit,
    ).extend(
        {
            cv.Optional(CONF_MODE, default="BOX"): cv.enum(
                number.NUMBER_MODES, upper=True
            ),
            cv.Optional(CONF_INITIAL_VALUE, default=initial): cv.float_range(
                min=mn, max=mx
            ),
        }
    )


def _text_schema():
    return text.text_schema(NodeText, icon="mdi:form-textbox", mode="TEXT").extend(
        {
            cv.Optional(CONF_INITIAL_VALUE, default=""): cv.All(
                cv.string_strict, cv.Length(max=TEXT_MAX)
            ),
        }
    )


def _nfc_text_schema(max_len, icon):
    return text.text_schema(NfcText, icon=icon, mode="TEXT").extend(
        {
            cv.Optional(CONF_INITIAL_VALUE, default=""): cv.All(
                cv.string_strict, cv.Length(max=max_len)
            ),
        }
    )


def _content_number_schema(key):
    _, mn, mx, initial, unit, icon = CONTENT_NUMBERS[key]
    return number.number_schema(
        ContentNumber,
        icon=icon,
        entity_category=ENTITY_CATEGORY_CONFIG,
        unit_of_measurement=unit,
    ).extend(
        {
            cv.Optional(CONF_MODE, default="BOX"): cv.enum(number.NUMBER_MODES, upper=True),
            cv.Optional(CONF_INITIAL_VALUE, default=initial): cv.float_range(min=mn, max=mx),
        }
    )


CONTENT_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(Bwry22Content),
        # pool of frames downloaded but not yet taken over by their slot (5512 B each, allocated at boot)
        cv.Optional(CONF_FRAME_BUFFERS, default=2): cv.int_range(min=1, max=4),
        cv.Optional(CONF_FETCH_TIMEOUT, default="20s"): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(seconds=2), max=cv.TimePeriod(seconds=120)),
        ),
        # initial "Dashboard URL" of every slot (used only while nothing is stored for the slot)
        cv.Optional(CONF_INITIAL_URL, default=""): cv.All(cv.string_strict, cv.Length(max=CONTENT_URL_MAX)),
    }
)


def _button_schema(key):
    _kind, icon, cat = BUTTONS[key]
    if cat:
        return button.button_schema(NodeButton, icon=icon, entity_category=cat)
    return button.button_schema(NodeButton, icon=icon)


NODE_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(Bwry22Node),
        cv.Required(CONF_SLOT): cv.int_range(min=1, max=MAX_NODES),
        # pre-seed: this slot holds the node with this EUI (applied at the first boot and whenever it changes)
        cv.Optional(CONF_EUI): validate_eui,
        # sub-device name (HA device); rename in HA keeps working, this is only the default
        cv.Required(CONF_NAME): cv.All(cv.string_strict, cv.Length(min=1, max=100)),
        cv.Required(CONF_SUB_DEVICE): cv.declare_id(Device),
        cv.Optional(CONF_LEGACY_PREFIX, default=""): cv.string,
        cv.Optional(CONF_LEGACY_ENTITY_NAMES, default=False): cv.boolean,
        cv.Optional(CONF_IMAGE_TRANSFER, default=True): cv.boolean,
        cv.Optional(CONF_BATTERY_VOLTAGE): sensor.sensor_schema(
            unit_of_measurement=UNIT_VOLT,
            accuracy_decimals=3,
            device_class=DEVICE_CLASS_VOLTAGE,
            state_class=STATE_CLASS_MEASUREMENT,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        cv.Optional(CONF_BATTERY_LEVEL): sensor.sensor_schema(
            unit_of_measurement=UNIT_PERCENT,
            accuracy_decimals=0,
            device_class=DEVICE_CLASS_BATTERY,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
        cv.Optional(CONF_TEMPERATURE): sensor.sensor_schema(
            unit_of_measurement=UNIT_CELSIUS,
            accuracy_decimals=1,
            device_class=DEVICE_CLASS_TEMPERATURE,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
        cv.Optional(CONF_RSSI): sensor.sensor_schema(
            unit_of_measurement=UNIT_DECIBEL_MILLIWATT,
            accuracy_decimals=0,
            device_class=DEVICE_CLASS_SIGNAL_STRENGTH,
            state_class=STATE_CLASS_MEASUREMENT,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        # unit / device class injected by _expand_slots (timestamp with time_id, else seconds since)
        cv.Optional(CONF_LAST_SEEN): sensor.sensor_schema(
            icon="mdi:clock-check-outline",
            accuracy_decimals=0,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        cv.Optional(CONF_CHECKIN_COUNT): sensor.sensor_schema(
            icon="mdi:counter",
            accuracy_decimals=0,
            state_class=STATE_CLASS_TOTAL_INCREASING,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        cv.Optional(CONF_DISPLAY_UP_TO_DATE): binary_sensor.binary_sensor_schema(
            icon="mdi:image-check-outline",
        ),
        cv.Optional(CONF_FIRMWARE_ROLLBACK): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_PROBLEM,
            icon="mdi:backup-restore",
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        cv.Optional(CONF_NODE_EUI): text_sensor.text_sensor_schema(
            icon="mdi:identifier",
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        cv.Optional(CONF_INTERVAL): _number_schema(CONF_INTERVAL),
        cv.Optional(CONF_LED_DURATION): _number_schema(CONF_LED_DURATION),
        cv.Optional(CONF_MIN_REFRESH_INTERVAL): _number_schema(
            CONF_MIN_REFRESH_INTERVAL
        ),
        cv.Optional(CONF_LED_RGB): light.light_schema(
            NodeLedOutput,
            light.LightType.RGB,
            icon="mdi:led-on",
            default_restore_mode="ALWAYS_OFF",
        ).extend(
            {
                cv.Optional(
                    CONF_DEFAULT_TRANSITION_LENGTH, default="0s"
                ): cv.positive_time_period_milliseconds,
            }
        ),
        cv.Optional(CONF_LED_WHITE): light.light_schema(
            NodeLedOutput,
            light.LightType.BINARY,
            icon="mdi:led-on",
            default_restore_mode="ALWAYS_OFF",
        ),
        cv.Optional(CONF_REFRESH_DISPLAY): _button_schema(CONF_REFRESH_DISPLAY),
        cv.Optional(CONF_REMOVE): _button_schema(CONF_REMOVE),
        cv.Optional(CONF_IDENTIFY): _button_schema(CONF_IDENTIFY),
        cv.Optional(CONF_LINE_1): _text_schema(),
        cv.Optional(CONF_LINE_2): _text_schema(),
        cv.Optional(CONF_LINE_3): _text_schema(),
        cv.Optional(CONF_FIRMWARE_UPDATE): update.update_schema(
            NodeUpdate, device_class="firmware", entity_category=ENTITY_CATEGORY_CONFIG
        ),
        # install the embedded node firmware automatically when the node runs an older one
        cv.Optional(CONF_AUTO_UPDATE, default=False): cv.boolean,
        cv.Optional(CONF_ACCENT_COLOR): select.select_schema(
            NodeSelect, icon="mdi:palette"
        ).extend(
            {
                cv.Optional(CONF_INITIAL_OPTION, default="red"): cv.one_of(
                    *ACCENT_OPTIONS, lower=True
                ),
            }
        ),
        # NFC record (display fw >= 0x0006); filled in by _expand_slots from the controller's nfc: default
        cv.Optional(CONF_NFC, default=True): cv.boolean,
        cv.Optional(CONF_NFC_RECORD): select.select_schema(
            NfcSelect, icon="mdi:nfc-variant"
        ).extend(
            {
                cv.Optional(CONF_INITIAL_OPTION, default="HA tag"): cv.one_of(
                    *NFC_RECORD_OPTIONS
                ),
            }
        ),
        cv.Optional(CONF_NFC_CUSTOM_URL): _nfc_text_schema(NFC_URL_MAX, "mdi:link-variant"),
        cv.Optional(CONF_NFC_STATE): _nfc_text_schema(NFC_STATE_MAX, "mdi:tag-text-outline"),
        cv.Optional(CONF_NFC_MIN_WRITE_INTERVAL): _number_schema(CONF_NFC_MIN_WRITE_INTERVAL),
        cv.Optional(CONF_NFC_STATUS): text_sensor.text_sensor_schema(
            icon="mdi:nfc-search-variant",
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        cv.Optional(CONF_NFC_WRITES): sensor.sensor_schema(
            icon="mdi:counter",
            accuracy_decimals=0,
            state_class=STATE_CLASS_TOTAL_INCREASING,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        # NFC tap event (display fw >= 0x0008): filled in by _expand_slots with the NFC entities
        cv.Optional(CONF_NFC_TAP_EVENT): event.event_schema(
            event.Event, icon="mdi:gesture-tap", device_class="button"
        ),
        cv.Optional(CONF_NFC_TAP): switch.switch_schema(
            NodeSwitch,
            icon="mdi:nfc-tap",
            entity_category=ENTITY_CATEGORY_CONFIG,
            default_restore_mode="RESTORE_DEFAULT_ON",
        ),
        cv.Optional(CONF_NFC_TAP_FEEDBACK): switch.switch_schema(
            NodeSwitch,
            icon="mdi:led-on",
            entity_category=ENTITY_CATEGORY_CONFIG,
            default_restore_mode="RESTORE_DEFAULT_OFF",
        ),
        # image pipeline (content_sources:): filled in by _expand_slots only when the option is set
        cv.Optional(CONF_CONTENT_SOURCE): select.select_schema(
            ContentSelect, icon="mdi:image-multiple", entity_category=ENTITY_CATEGORY_CONFIG
        ).extend(
            {
                cv.Optional(CONF_INITIAL_OPTION, default="Tekst"): cv.one_of(*CONTENT_OPTIONS),
            }
        ),
        cv.Optional(CONF_DASHBOARD_URL): text.text_schema(
            ContentText, icon="mdi:link-variant", mode="TEXT", entity_category=ENTITY_CATEGORY_CONFIG
        ),
        cv.Optional(CONF_DASHBOARD_INTERVAL): _content_number_schema(CONF_DASHBOARD_INTERVAL),
        cv.Optional(CONF_REFRESH_FROM_HOUR): _content_number_schema(CONF_REFRESH_FROM_HOUR),
        cv.Optional(CONF_REFRESH_TO_HOUR): _content_number_schema(CONF_REFRESH_TO_HOUR),
        cv.Optional(CONF_SKIP_UNCHANGED): switch.switch_schema(
            ContentSwitch,
            icon="mdi:image-sync-outline",
            entity_category=ENTITY_CATEGORY_CONFIG,
            default_restore_mode="RESTORE_DEFAULT_ON",
        ),
        cv.Optional(CONF_RENDER_DASHBOARD): button.button_schema(ContentButton, icon="mdi:image-refresh"),
        cv.Optional(CONF_DASHBOARD_STATUS): text_sensor.text_sensor_schema(
            icon="mdi:image-check", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
        ),
    }
).extend(cv.COMPONENT_SCHEMA)


def _expand_slots(config):
    """Turn `max_nodes` + the optional `nodes:` entries into exactly max_nodes slot configs: place every entry in
    its slot (`slot:` or the next free one), give every slot its sub-device and every entity its default name and
    device_id."""
    if not isinstance(config, dict):
        return config
    config = dict(config)
    try:
        n = int(config.get(CONF_MAX_NODES, DEFAULT_MAX_NODES))
    except (TypeError, ValueError):
        return config  # the schema reports it
    if not 1 <= n <= MAX_NODES:
        return config
    nodes = config.get(CONF_NODES)
    if nodes is None:
        nodes = []
    if isinstance(nodes, dict):
        nodes = [nodes]
    if not isinstance(nodes, list) or not all(isinstance(x, dict) for x in nodes):
        return config
    if len(nodes) > n:
        raise cv.Invalid(f"{len(nodes)} entries under nodes: but max_nodes is {n}", [CONF_NODES])
    slots = [None] * n
    rest = []
    for i, node in enumerate(nodes):
        if CONF_SLOT in node:
            try:
                s = int(node[CONF_SLOT])
            except (TypeError, ValueError) as e:
                raise cv.Invalid("slot must be a number", [CONF_NODES, i, CONF_SLOT]) from e
            if not 1 <= s <= n:
                raise cv.Invalid(f"slot must be 1..{n} (max_nodes)", [CONF_NODES, i, CONF_SLOT])
            if slots[s - 1] is not None:
                raise cv.Invalid(f"slot {s} is used by two nodes: entries", [CONF_NODES, i, CONF_SLOT])
            slots[s - 1] = node
        else:
            rest.append(node)
    for node in rest:
        slots[slots.index(None)] = node
    taken_ids = {str(x[CONF_ID]) for x in nodes if CONF_ID in x}
    has_time = CONF_TIME_ID in config
    has_fw = bool(config.get(CONF_NODE_FIRMWARE))
    base_labels = dict(ENTITY_LABELS)
    if has_fw:
        base_labels.update(FIRMWARE_LABELS)
    nfc_default = config.get(CONF_NFC, True)
    content_on = CONF_CONTENT_SOURCES in config
    if content_on and config[CONF_CONTENT_SOURCES] is None:
        config[CONF_CONTENT_SOURCES] = {}
    out = []
    for i, node in enumerate(slots):
        from_yaml = node is not None
        node = dict(node or {})
        node[CONF_SLOT] = i + 1
        nfc_on = node.get(CONF_NFC, nfc_default)
        if not isinstance(nfc_on, bool):
            nfc_on = cv.boolean(nfc_on)
        node[CONF_NFC] = nfc_on
        labels = dict(base_labels)
        if nfc_on:
            labels.update(NFC_LABELS)
        else:
            for key in NFC_LABELS:
                if key in node:
                    raise cv.Invalid(f"slot {i + 1}: {key} needs nfc: true", [CONF_NODES])
        if CONF_ID not in node:
            cand = f"bwry22_{i + 1}"
            node[CONF_ID] = cand if cand not in taken_ids else f"bwry22_slot_{i + 1}"
        had_name = from_yaml and bool(node.get(CONF_NAME))
        node_name = str(node.get(CONF_NAME) or SLOT_NAME.format(i + 1)).strip()
        node[CONF_NAME] = node_name
        # fixed id: its hash is the sub-device id Home Assistant keys the device on - never derive it from names
        device_ref = f"bwry22_device_{i + 1}"
        node[CONF_SUB_DEVICE] = device_ref
        # pre-slot-pool entities were named "<node name> <label>" on the main device: their stored values
        # (texts, numbers, accent) are looked up under those names once (migration)
        if had_name:
            node.setdefault(CONF_LEGACY_PREFIX, node_name)
        legacy_names = bool(node.get(CONF_LEGACY_ENTITY_NAMES, False))
        for key, label in labels.items():
            sub = node.get(key)
            sub = {} if sub is None else dict(sub)
            sub.setdefault(CONF_NAME, f"{node_name} {label}" if legacy_names else label)
            sub.setdefault(CONF_DEVICE_ID, device_ref)
            if key == CONF_LAST_SEEN:
                if has_time:
                    sub.setdefault(CONF_DEVICE_CLASS, DEVICE_CLASS_TIMESTAMP)
                else:
                    sub.setdefault(CONF_UNIT_OF_MEASUREMENT, UNIT_SECOND)
                    sub.setdefault(CONF_STATE_CLASS, STATE_CLASS_MEASUREMENT)
            node[key] = sub
        for key, label in CONTENT_LABELS.items():
            if not content_on:
                if key in node:
                    raise cv.Invalid(f"slot {i + 1}: {key} needs {CONF_CONTENT_SOURCES}:", [CONF_NODES])
                continue
            sub = node.get(key)
            sub = {} if sub is None else dict(sub)
            sub.setdefault(CONF_NAME, label)
            sub.setdefault(CONF_DEVICE_ID, device_ref)
            node[key] = sub
        out.append(node)
    config[CONF_NODES] = out
    config[CONF_MAX_NODES] = n
    for key, label in CONTROLLER_LABELS.items():
        sub = config.get(key)
        sub = {} if sub is None else dict(sub)
        sub.setdefault(CONF_NAME, label)
        config[key] = sub
    return config


# ---- node firmware release (.bwfw, tools/fwsign.py) ------------------------------------------------------
REL_MAGIC = b"BWFW"
SLOT_ADDR = (0x04000, 0x20000)
SLOT_SIZE = 0x1C000
IMG_MAGIC = 0x464C5A4B
PRODUCT = 0xB022


def parse_release(data):
    """Container check (same rules as tools/fwsign.py parse_release); signatures are checked by the node's
    bootloader, the controller only needs intact slot images. Returns (version, [(image, crc), (image, crc)])."""
    if len(data) < 64 or data[:4] != REL_MAGIC:
        raise ValueError("not a BWRY 2.2 HA node firmware release (.bwfw)")
    _m, cver, count, version, product, _bt = struct.unpack_from("<4sHHHHI", data)
    if cver != 1 or count != 2 or product != PRODUCT:
        raise ValueError(f"unsupported release (container v{cver}, {count} images, product 0x{product:04x})")
    if zlib.crc32(data[:48]) != struct.unpack_from("<I", data, 48)[0]:
        raise ValueError("release header CRC mismatch")
    slots = []
    for i in range(2):
        off, ln, addr, crc = struct.unpack_from("<IIII", data, 16 + 16 * i)
        img = data[off : off + ln]
        if len(img) != ln or zlib.crc32(img) != crc or addr != SLOT_ADDR[i]:
            raise ValueError(f"slot {'AB'[i]} image damaged")
        magic, _hv, hsize, slot_addr, body_len, ver, prod = struct.unpack_from("<IHHIIHH", img)
        if (magic, slot_addr, ver, prod) != (IMG_MAGIC, addr, version, PRODUCT) or ln != hsize + body_len or ln > SLOT_SIZE:
            raise ValueError(f"slot {'AB'[i]} header does not match the release")
        slots.append((img, crc))
    return version, slots


def validate_node_firmware(value):
    path = cv.file_(value)
    try:
        data = path.read_bytes()
        version, _ = parse_release(data)
    except (OSError, ValueError) as e:
        raise cv.Invalid(f"node_firmware {path}: {e}") from e
    if version < 3:
        raise cv.Invalid("node_firmware: releases below fw 0x0003 have no A/B support")
    return path


def _validate_unique_eui(config):
    seen = {}
    for node in config[CONF_NODES]:
        if CONF_EUI not in node:
            continue
        if node[CONF_EUI] in seen:
            raise cv.Invalid(
                f"EUI {node[CONF_EUI]:016x} is used by both '{seen[node[CONF_EUI]]}' and '{node[CONF_NAME]}'"
            )
        seen[node[CONF_EUI]] = node[CONF_NAME]
    return config


SLOT_CONFIG_SCHEMA = cv.All(
    _expand_slots,
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Bwry22Controller),
            cv.Optional(CONF_CHANNEL, default=25): cv.int_range(min=11, max=26),
            cv.Optional(CONF_PAN_ID, default=0x4B4C): cv.hex_uint16_t,
            # 5 dBm: the 20 dBm default browned out the C6 on weak USB power (measured on ctrl_c6)
            cv.Optional(CONF_TX_POWER, default=5): cv.int_range(min=-15, max=20),
            cv.Optional(CONF_COEX_RX_PRIORITY, default="low"): cv.enum(
                COEX_PRIORITIES, lower=True
            ),
            cv.Optional(CONF_COEX_TXRX_PRIORITY, default="high"): cv.enum(
                COEX_PRIORITIES, lower=True
            ),
            # hunt windows (node not heard yet / lost, pairing): default middle (Wi-Fi may preempt them);
            # no default here so the generated code of existing YAMLs stays the same
            cv.Optional(CONF_COEX_HUNT_PRIORITY): cv.enum(COEX_PRIORITIES, lower=True),
            # Sleep the 802.15.4 receiver until Wi-Fi is connected: with it always on the
            # C6 Wi-Fi scan finds no networks (shared RF front-end).
            cv.Optional(CONF_PAUSE_WITHOUT_WIFI, default=True): cv.boolean,
            cv.Optional(CONF_TIME_ID): cv.use_id(time_.RealTimeClock),
            # signed node firmware release (.bwfw from tools/fwsign.py), embedded into the controller flash
            cv.Optional(CONF_NODE_FIRMWARE): validate_node_firmware,
            # NFC record entities for every slot (a slot's own nfc: overrides it); "HA tag + state" carries the
            # state as URI query ?s=<state> (default) or as a second NDEF Text record (design decision 4)
            cv.Optional(CONF_NFC, default=True): cv.boolean,
            cv.Optional(CONF_NFC_STATE_FORMAT, default="query"): cv.enum(NFC_STATE_FORMATS, lower=True),
            # tap listen windows for unscheduled TAP check-ins (change nfc-tap-event, design decision 9)
            cv.Optional(CONF_NFC_TAP_LISTEN, default=True): cv.boolean,
            cv.GenerateID(CONF_FW_DATA_ID): cv.declare_id(cg.uint8),
            # slot pool: one HA sub-device per slot
            cv.Optional(CONF_MAX_NODES, default=DEFAULT_MAX_NODES): cv.int_range(min=1, max=MAX_NODES),
            cv.Optional(CONF_PAIRING_TIMEOUT, default="5min"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(seconds=10), max=cv.TimePeriod(hours=2)),
            ),
            cv.Optional(CONF_PAIRING_MODE): switch.switch_schema(
                PairingSwitch, icon="mdi:link-plus", default_restore_mode="ALWAYS_OFF"
            ),
            cv.Optional(CONF_DISCOVERED_NODES): text_sensor.text_sensor_schema(
                icon="mdi:radar", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
            ),
            cv.Optional(CONF_PAIRING_STATUS): text_sensor.text_sensor_schema(
                icon="mdi:information-outline"
            ),
            # crash diagnostics (incident 2026-12-26): reset reason + breadcrumb of the previous run; opt-in, so the
            # production config without it generates the same main.cpp
            cv.Optional(CONF_LAST_RESET): text_sensor.text_sensor_schema(
                icon="mdi:restart-alert", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
            ),
            cv.Optional(CONF_ADD_NODE): text.text_schema(
                AddNodeText, icon="mdi:plus-box-outline", mode="TEXT", entity_category=ENTITY_CATEGORY_CONFIG
            ),
            # action bwry22_slot_export (slot settings as HA events for the later migration); off by default so the
            # production YAML keeps its action list
            cv.Optional(CONF_SLOT_EXPORT): cv.boolean,
            # image pipeline (change ha-image-pipeline): per-slot content source + download task; replaces the
            # package pakiety/bwry22-dashboard.yaml
            cv.Optional(CONF_CONTENT_SOURCES): CONTENT_SCHEMA,
            # filled in by _expand_slots: exactly max_nodes entries
            cv.Required(CONF_NODES): cv.All(
                cv.ensure_list(NODE_SCHEMA), cv.Length(min=1, max=MAX_NODES)
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_unique_eui,
    cv.only_on_esp32,
    only_on_variant(
        supported=[VARIANT_ESP32C6, VARIANT_ESP32H2, VARIANT_ESP32C5],
        msg_prefix="IEEE 802.15.4 (bwry22)",
    ),
)


def _bridge_defaults(config):
    """Bridge mode: every controller entity gets its default name (fixed list, design decision 7)."""
    config = dict(config)
    for key, label in BRIDGE_LABELS.items():
        sub = config.get(key)
        sub = {} if sub is None else dict(sub)
        sub.setdefault(CONF_NAME, label)
        config[key] = sub
    return config


def _bridge_max_nodes(value):
    value = cv.int_(value)
    if not 1 <= value <= BRIDGE_MAX_NODES:
        raise cv.Invalid(f"max_nodes in mode: bridge is 1..{BRIDGE_MAX_NODES} (measured maximum), got {value}")
    return value


def _validate_bench_sim(config):
    if CONF_BENCH_SIM in config and (
        config[CONF_CHANNEL] == PRODUCTION_CHANNEL or config[CONF_PAN_ID] == PRODUCTION_PAN_ID
    ):
        raise cv.Invalid(
            f"bench_sim: virtual displays are for the bench only - not with channel {PRODUCTION_CHANNEL} / "
            f"pan_id 0x{PRODUCTION_PAN_ID:04X} (production); use e.g. channel 15 / pan_id 0x5350",
            [CONF_BENCH_SIM],
        )
    return config


BRIDGE_CONFIG_SCHEMA = cv.All(
    _bridge_defaults,
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Bwry22Controller),
            cv.GenerateID(CONF_BRIDGE_ID): cv.declare_id(Bwry22Bridge),
            cv.Required(CONF_MODE): cv.one_of(MODE_BRIDGE, lower=True),
            cv.Optional(CONF_CHANNEL, default=25): cv.int_range(min=11, max=26),
            cv.Optional(CONF_PAN_ID, default=0x4B4C): cv.hex_uint16_t,
            cv.Optional(CONF_TX_POWER, default=5): cv.int_range(min=-15, max=20),
            cv.Optional(CONF_COEX_RX_PRIORITY, default="low"): cv.enum(COEX_PRIORITIES, lower=True),
            cv.Optional(CONF_COEX_TXRX_PRIORITY, default="high"): cv.enum(COEX_PRIORITIES, lower=True),
            cv.Optional(CONF_COEX_HUNT_PRIORITY): cv.enum(COEX_PRIORITIES, lower=True),
            cv.Optional(CONF_PAUSE_WITHOUT_WIFI, default=True): cv.boolean,
            cv.Optional(CONF_NODE_FIRMWARE): validate_node_firmware,
            cv.Optional(CONF_NFC_STATE_FORMAT, default="query"): cv.enum(NFC_STATE_FORMATS, lower=True),
            cv.Optional(CONF_NFC_TAP_LISTEN, default=True): cv.boolean,
            cv.GenerateID(CONF_FW_DATA_ID): cv.declare_id(cg.uint8),
            cv.Optional(CONF_MAX_NODES, default=BRIDGE_DEFAULT_MAX_NODES): _bridge_max_nodes,
            cv.Optional(CONF_IMAGE_BUFFERS, default=4): cv.int_range(min=1, max=8),
            cv.Optional(CONF_EVENT_QUEUE, default=64): cv.int_range(min=16, max=512),
            cv.Optional(CONF_PAIRING_TIMEOUT, default="5min"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(seconds=10), max=cv.TimePeriod(hours=2)),
            ),
            cv.Optional(CONF_BENCH_SIM): cv.Schema(
                {
                    cv.Required(CONF_SIM_NODES): cv.int_range(min=1, max=BRIDGE_MAX_NODES),
                    cv.Optional(CONF_INTERVAL, default="60s"): cv.All(
                        cv.positive_time_period_seconds,
                        cv.Range(min=cv.TimePeriod(seconds=5), max=cv.TimePeriod(seconds=3600)),
                    ),
                    cv.Optional(CONF_TAP_PERMILLE, default=20): cv.int_range(min=0, max=1000),
                }
            ),
            cv.Optional(CONF_PAIRING_MODE): switch.switch_schema(
                BridgePairingSwitch, icon="mdi:link-plus", default_restore_mode="ALWAYS_OFF"
            ),
            **{
                cv.Optional(key): sensor.sensor_schema(
                    icon=icon,
                    accuracy_decimals=0,
                    state_class=STATE_CLASS_MEASUREMENT,
                    entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                    **({"unit_of_measurement": unit} if unit else {}),
                )
                for key, (_setter, icon, unit) in BRIDGE_SENSORS.items()
            },
            cv.Optional(CONF_TABLE_FULL): binary_sensor.binary_sensor_schema(
                device_class=DEVICE_CLASS_PROBLEM, icon="mdi:table-alert", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
            ),
            cv.Optional(CONF_NODE_FIRMWARE_RELEASE): text_sensor.text_sensor_schema(
                icon="mdi:package-variant", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_bench_sim,
    cv.only_on_esp32,
    only_on_variant(
        supported=[VARIANT_ESP32C6, VARIANT_ESP32H2, VARIANT_ESP32C5],
        msg_prefix="IEEE 802.15.4 (bwry22)",
    ),
)

# options that exist only in one mode (clear error instead of "extra keys not allowed")
SLOT_ONLY_KEYS = (CONF_NODES, CONF_NFC, CONF_ADD_NODE, CONF_PAIRING_STATUS, CONF_SLOT_EXPORT, CONF_TIME_ID,
                  CONF_DISCOVERED_NODES, CONF_CONTENT_SOURCES, CONF_LAST_RESET)
BRIDGE_ONLY_KEYS = (CONF_IMAGE_BUFFERS, CONF_EVENT_QUEUE, CONF_BENCH_SIM, *BRIDGE_SENSORS, CONF_TABLE_FULL,
                    CONF_NODE_FIRMWARE_RELEASE)


def CONFIG_SCHEMA(config):  # noqa: N802 - ESPHome looks the validator up by this name
    """`mode: slots` (default, today's slot pool) or `mode: bridge` (bridge front, contract proto 1)."""
    if not isinstance(config, dict):
        raise cv.Invalid("expected a dictionary")
    mode = str(config.get(CONF_MODE, MODE_SLOTS)).strip().lower()
    if mode == MODE_BRIDGE:
        for key in SLOT_ONLY_KEYS:
            if key in config:
                raise cv.Invalid(
                    f"{key}: is not available in mode: bridge (slot mode only; displays are added from Home "
                    "Assistant with the bwry22_adopt action)",
                    [key],
                )
        return BRIDGE_CONFIG_SCHEMA(config)
    if mode != MODE_SLOTS:
        raise cv.Invalid(f"mode must be '{MODE_SLOTS}' or '{MODE_BRIDGE}', got '{mode}'", [CONF_MODE])
    for key in BRIDGE_ONLY_KEYS:
        if key in config:
            raise cv.Invalid(f"{key}: needs mode: bridge", [key])
    if CONF_CONTENT_SOURCES in config and isinstance(CORE.raw_config, dict):
        # before the per-entity checks of the package report "Duplicate ... entity" without the reason
        _content_validate(CORE.raw_config)
    config = {k: v for k, v in config.items() if k != CONF_MODE}  # slot output stays as before the mode switch
    return SLOT_CONFIG_SCHEMA(config)


def _needs_api_events(full, what):
    """Bridge mode / slot export: actions from C++ and HA events need custom_services + homeassistant_services."""
    if "api" not in full:
        raise cv.Invalid(f"bwry22 {what} needs the native API (api:)")
    api_conf = full["api"]
    api_conf["custom_services"] = True
    api_conf["homeassistant_services"] = True


def _final_validate(config):
    """Register every slot as a sub-device (esphome: devices:), so the core creates the Device objects the slot
    entities point to."""
    full = fv.full_config.get()
    if config.get(CONF_MODE) == MODE_BRIDGE:
        for disp in full.get("display", []) or []:
            if disp.get("platform") == "bwry22":
                raise cv.Invalid(
                    "display: platform: bwry22 is not available in mode: bridge - frames are rendered in Home "
                    "Assistant and sent with bwry22_put_frame"
                )
        _needs_api_events(full, "mode: bridge")
        return config
    if config.get(CONF_SLOT_EXPORT):
        _needs_api_events(full, "slot_export: true")
    if CONF_CONTENT_SOURCES in config:
        _content_validate(full)
    esph = full[CONF_ESPHOME]
    devices = esph.get(CONF_DEVICES)
    if devices is None:
        devices = []
        esph[CONF_DEVICES] = devices
    have = {str(d[CONF_ID].id) for d in devices}
    for node in config[CONF_NODES]:
        dev_id = node[CONF_SUB_DEVICE]
        if dev_id.id in have:
            raise cv.Invalid(
                f"esphome: devices: already has an id '{dev_id.id}' (reserved for bwry22 slot {node[CONF_SLOT]})"
            )
        devices.append({CONF_ID: dev_id, CONF_NAME: node[CONF_NAME], CONF_RELATION: "via"})
    return config


def _content_validate(full):
    """content_sources: replaces pakiety/bwry22-dashboard.yaml - both at once would draw two different images for
    slot 1 and keep two entity sets with the same names."""
    found = []

    def walk(v):
        if isinstance(v, dict):
            for k, x in v.items():
                if k == CONF_ID and str(getattr(x, "id", x)) in DASHBOARD_PACKAGE_IDS:
                    found.append(str(getattr(x, "id", x)))
                else:
                    walk(x)
        elif isinstance(v, list):
            for x in v:
                walk(x)

    for domain in ("image", "select", "text", "online_image"):
        walk(full.get(domain))
    if found:
        raise cv.Invalid(
            f"{CONF_CONTENT_SOURCES}: replaces the package pakiety/bwry22-dashboard.yaml (found id "
            f"'{found[0]}') - remove its line under packages: (the slot 1 settings are kept)"
        )


FINAL_VALIDATE_SCHEMA = _final_validate


def _radio_idf():
    # --- ESP-IDF: 802.15.4 driver + Wi-Fi/802.15.4 software coexistence
    include_builtin_idf_component("ieee802154")
    include_builtin_idf_component("esp_hal_ieee802154")
    add_idf_sdkconfig_option("CONFIG_IEEE802154_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_IEEE802154_RX_BUFFER_SIZE", 32)
    if "wifi" in CORE.config:
        # CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y + esp_coex component; the C++ side calls
        # esp_coex_wifi_i154_enable() and sets the 802.15.4 coex priorities.
        request_software_coexistence()


async def _radio_core(config, controller):
    """Settings of the shared radio core (both modes)."""
    cg.add(controller.set_channel(config[CONF_CHANNEL]))
    cg.add(controller.set_pan_id(config[CONF_PAN_ID]))
    cg.add(controller.set_tx_power(config[CONF_TX_POWER]))
    cg.add(controller.set_coex_rx_priority(config[CONF_COEX_RX_PRIORITY]))
    cg.add(controller.set_coex_txrx_priority(config[CONF_COEX_TXRX_PRIORITY]))
    if CONF_COEX_HUNT_PRIORITY in config:
        cg.add(controller.set_coex_hunt_priority(config[CONF_COEX_HUNT_PRIORITY]))
    cg.add(controller.set_pause_without_wifi(config[CONF_PAUSE_WITHOUT_WIFI]))
    cg.add(controller.set_pairing_timeout(config[CONF_PAIRING_TIMEOUT].total_milliseconds))
    cg.add(controller.set_nfc_state_format(config[CONF_NFC_STATE_FORMAT]))
    cg.add(controller.set_nfc_tap_listen(config[CONF_NFC_TAP_LISTEN]))
    if CONF_TIME_ID in config:  # slot mode only ("Last seen" timestamps)
        clock = await cg.get_variable(config[CONF_TIME_ID])
        cg.add(controller.set_time(clock))
    if CONF_NODE_FIRMWARE in config:
        version, slots = parse_release(config[CONF_NODE_FIRMWARE].read_bytes())
        data = slots[0][0] + slots[1][0]
        arr = cg.progmem_array(config[CONF_FW_DATA_ID], [HexInt(b) for b in data])
        len_a = len(slots[0][0])
        cg.add(
            controller.set_node_firmware(
                version,
                arr,
                len_a,
                cg.RawExpression(f"0x{slots[0][1]:08X}UL"),
                cg.RawExpression(f"{arr} + {len_a}"),
                len(slots[1][0]),
                cg.RawExpression(f"0x{slots[1][1]:08X}UL"),
            )
        )


async def _bridge_to_code(config):
    _radio_idf()
    cg.add_define("USE_BWRY22_BRIDGE")
    cg.add_define("BWRY22_RADIO_NODES", config[CONF_MAX_NODES])
    controller = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(controller, config)
    await _radio_core(config, controller)
    bridge = cg.new_Pvariable(config[CONF_BRIDGE_ID])
    await cg.register_component(bridge, {})
    cg.add(bridge.set_controller(controller))
    cg.add(bridge.set_max_nodes(config[CONF_MAX_NODES]))
    cg.add(bridge.set_image_buffers(config[CONF_IMAGE_BUFFERS]))
    cg.add(bridge.set_event_queue(config[CONF_EVENT_QUEUE]))
    cg.add(bridge.set_pairing_timeout(config[CONF_PAIRING_TIMEOUT].total_milliseconds))
    cg.add(bridge.set_nfc_state_format(config[CONF_NFC_STATE_FORMAT]))
    if CONF_BENCH_SIM in config:
        sim = config[CONF_BENCH_SIM]
        cg.add(bridge.set_bench_sim(sim[CONF_SIM_NODES], sim[CONF_INTERVAL].total_seconds, sim[CONF_TAP_PERMILLE]))
    sw = await switch.new_switch(config[CONF_PAIRING_MODE])
    cg.add(sw.set_bridge(bridge))
    cg.add(bridge.set_pairing_switch(sw))
    for key, (setter, _icon, _unit) in BRIDGE_SENSORS.items():
        s = await sensor.new_sensor(config[key])
        cg.add(getattr(bridge, setter)(s))
    bs = await binary_sensor.new_binary_sensor(config[CONF_TABLE_FULL])
    cg.add(bridge.set_table_full_binary_sensor(bs))
    ts = await text_sensor.new_text_sensor(config[CONF_NODE_FIRMWARE_RELEASE])
    cg.add(bridge.set_release_text_sensor(ts))


async def to_code(config):
    if config.get(CONF_MODE) == MODE_BRIDGE:
        await _bridge_to_code(config)
        return
    _radio_idf()

    # shared radio core: capacity of the radio tables (slot mode: always MAX_NODES, so the RAM does not depend
    # on max_nodes and a later max_nodes change needs no new layout)
    cg.add_define("BWRY22_RADIO_NODES", MAX_NODES)

    controller = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(controller, config)
    await _radio_core(config, controller)
    if config.get(CONF_SLOT_EXPORT):
        cg.add_define("USE_BWRY22_SLOT_EXPORT")
        exp_id = ID("bwry22_slot_export", is_declaration=True, type=Bwry22SlotExport)
        # declared here, not in the schema (the production config output stays unchanged): register it as a component
        CORE.component_ids.add(str(exp_id))
        exp = cg.new_Pvariable(exp_id)
        await cg.register_component(exp, {})
        cg.add(exp.set_controller(controller))

    content = None
    if CONF_CONTENT_SOURCES in config:
        content = await _content_to_code(config[CONF_CONTENT_SOURCES], controller)

    # controller entities (main device)
    if CONF_PAIRING_MODE in config:
        sw = await switch.new_switch(config[CONF_PAIRING_MODE])
        cg.add(sw.set_controller(controller))
        cg.add(controller.set_pairing_switch(sw))
    if CONF_DISCOVERED_NODES in config:
        ts = await text_sensor.new_text_sensor(config[CONF_DISCOVERED_NODES])
        cg.add(controller.set_discovered_text_sensor(ts))
    if CONF_PAIRING_STATUS in config:
        ts = await text_sensor.new_text_sensor(config[CONF_PAIRING_STATUS])
        cg.add(controller.set_status_text_sensor(ts))
    if CONF_LAST_RESET in config:
        ts = await text_sensor.new_text_sensor(config[CONF_LAST_RESET])
        cg.add(controller.set_last_reset_text_sensor(ts))
    if CONF_ADD_NODE in config:
        t = await text.new_text(config[CONF_ADD_NODE], min_length=0, max_length=40)
        cg.add(t.set_controller(controller))
        cg.add(controller.set_add_node_text(t))

    for tconf in config[CONF_NODES]:
        node = cg.new_Pvariable(tconf[CONF_ID])
        await cg.register_component(node, tconf)
        cg.add(node.set_controller(controller))
        cg.add(node.set_slot(tconf[CONF_SLOT]))
        if CONF_EUI in tconf:
            cg.add(node.set_seed_eui(cg.RawExpression(f"0x{tconf[CONF_EUI]:016X}ULL")))
        cg.add(node.set_name(tconf[CONF_NAME]))
        cg.add(node.set_image_transfer(tconf[CONF_IMAGE_TRANSFER]))
        cg.add(node.set_nfc_enabled(tconf[CONF_NFC]))
        cg.add(controller.register_node(node))
        prefix = tconf[CONF_LEGACY_PREFIX]

        def legacy(key, prefix=prefix):
            # the key also changes with legacy_entity_names: it is XORed with the sub-device id now
            if not prefix:
                return [0, 0, 0]
            label = ENTITY_LABELS.get(key)
            if label is None:  # entities newer than the slot pool: nothing to migrate
                return [0, 0, 0]
            return legacy_pref_keys(f"{prefix} {label}") + [0]

        for key, setter in (
            (CONF_NFC_WRITES, node.set_nfc_writes_sensor),
            (CONF_BATTERY_VOLTAGE, node.set_battery_voltage_sensor),
            (CONF_BATTERY_LEVEL, node.set_battery_level_sensor),
            (CONF_TEMPERATURE, node.set_temperature_sensor),
            (CONF_RSSI, node.set_rssi_sensor),
            (CONF_CHECKIN_COUNT, node.set_checkin_count_sensor),
        ):
            if key in tconf:
                cg.add(setter(await sensor.new_sensor(tconf[key])))
        if CONF_LAST_SEEN in tconf:
            conf = tconf[CONF_LAST_SEEN]
            s = await sensor.new_sensor(conf)
            is_ts = conf.get(CONF_DEVICE_CLASS) == DEVICE_CLASS_TIMESTAMP
            cg.add(node.set_last_seen_sensor(s, is_ts))
        if CONF_DISPLAY_UP_TO_DATE in tconf:
            bs = await binary_sensor.new_binary_sensor(tconf[CONF_DISPLAY_UP_TO_DATE])
            cg.add(node.set_up_to_date_binary_sensor(bs))
        if CONF_FIRMWARE_ROLLBACK in tconf:
            bs = await binary_sensor.new_binary_sensor(tconf[CONF_FIRMWARE_ROLLBACK])
            cg.add(node.set_rollback_binary_sensor(bs))
        if CONF_NODE_EUI in tconf:
            ts = await text_sensor.new_text_sensor(tconf[CONF_NODE_EUI])
            cg.add(node.set_eui_text_sensor(ts))
        if CONF_NFC_STATUS in tconf:
            ts = await text_sensor.new_text_sensor(tconf[CONF_NFC_STATUS])
            cg.add(node.set_nfc_status_text_sensor(ts))
        if CONF_NFC_RECORD in tconf:
            conf = tconf[CONF_NFC_RECORD]
            sel = await select.new_select(conf, options=NFC_RECORD_OPTIONS)
            cg.add(sel.set_node(node))
            cg.add(sel.set_initial_index(NFC_RECORD_OPTIONS.index(conf[CONF_INITIAL_OPTION])))
            cg.add(node.set_nfc_mode_select(sel))
        for kind, (key, max_len) in enumerate(
            ((CONF_NFC_CUSTOM_URL, NFC_URL_MAX), (CONF_NFC_STATE, NFC_STATE_MAX))
        ):
            if key in tconf:
                conf = tconf[key]
                t = await text.new_text(conf, min_length=0, max_length=max_len)
                cg.add(t.set_node(node, kind))
                cg.add(t.set_initial_value(conf[CONF_INITIAL_VALUE]))
                cg.add(node.set_nfc_text(kind, t))
        if CONF_NFC_TAP_EVENT in tconf:
            ev = await event.new_event(tconf[CONF_NFC_TAP_EVENT], event_types=NFC_TAP_EVENT_TYPES)
            cg.add(node.set_nfc_tap_event(ev))
        for kind, key in enumerate((CONF_NFC_TAP, CONF_NFC_TAP_FEEDBACK)):
            if key in tconf:
                sw = await switch.new_switch(tconf[key])
                cg.add(sw.set_node(node, kind))
                cg.add(node.set_switch(kind, sw))

        for key, (kind, mn, mx, _initial, _unit, _icon) in NUMBERS.items():
            if key not in tconf:
                continue
            conf = tconf[key]
            n = await number.new_number(conf, min_value=mn, max_value=mx, step=1)
            cg.add(n.set_node(node, kind))
            cg.add(n.set_initial_value(conf[CONF_INITIAL_VALUE]))
            cg.add(n.set_legacy_keys(*legacy(key)))
            cg.add(node.set_number(kind, n))

        for i, key in enumerate((CONF_LINE_1, CONF_LINE_2, CONF_LINE_3)):
            if key not in tconf:
                continue
            conf = tconf[key]
            t = await text.new_text(conf, min_length=0, max_length=TEXT_MAX)
            cg.add(t.set_node(node))
            cg.add(t.set_initial_value(conf[CONF_INITIAL_VALUE]))
            cg.add(t.set_legacy_keys(*legacy(key)))
            cg.add(node.set_line_text(i, t))

        if CONF_ACCENT_COLOR in tconf:
            conf = tconf[CONF_ACCENT_COLOR]
            sel = await select.new_select(conf, options=ACCENT_OPTIONS)
            cg.add(sel.set_node(node))
            cg.add(sel.set_initial_index(ACCENT_OPTIONS.index(conf[CONF_INITIAL_OPTION])))
            cg.add(sel.set_legacy_keys(*legacy(CONF_ACCENT_COLOR)))
            cg.add(node.set_accent_select(sel))

        for key, (kind, _icon, _cat) in BUTTONS.items():
            if key in tconf:
                b = await button.new_button(tconf[key])
                cg.add(b.set_node(node, kind))

        if CONF_FIRMWARE_UPDATE in tconf:
            u = await update.new_update(tconf[CONF_FIRMWARE_UPDATE])
            cg.add(u.set_node(node))
            cg.add(node.set_update(u))
        cg.add(node.set_auto_update(tconf[CONF_AUTO_UPDATE]))

        for kind, key in enumerate((CONF_LED_RGB, CONF_LED_WHITE)):
            if key in tconf:
                out = await light.new_light(tconf[key], node, kind)
                cg.add(node.set_led_output(kind, out))

        if content is not None:
            await _content_slot_to_code(content, node, tconf)


async def _content_to_code(conf, controller):
    """Image pipeline: download task + frame pool (bwry22_pipeline.cpp), pngle and the ESP-IDF HTTP client."""
    from esphome.components import esp32

    cg.add_define("USE_BWRY22_CONTENT")
    cg.add_library("kikuchan98/pngle", "1.1.0")  # the same decoder (and version) as online_image
    esp32.request_http_client()
    content = cg.new_Pvariable(conf[CONF_ID])
    await cg.register_component(content, {})
    cg.add(content.set_controller(controller))
    cg.add(content.set_frame_buffers(conf[CONF_FRAME_BUFFERS]))
    cg.add(content.set_fetch_timeout(conf[CONF_FETCH_TIMEOUT].total_milliseconds))
    cg.add(content.set_initial_url(conf[CONF_INITIAL_URL]))
    return content


async def _content_slot_to_code(content, node, tconf):
    idx = tconf[CONF_SLOT] - 1
    cg.add(content.set_node(idx, node))
    cg.add(node.set_content(content))
    conf = tconf[CONF_CONTENT_SOURCE]
    sel = await select.new_select(conf, options=CONTENT_OPTIONS)
    cg.add(sel.set_content(content, idx))
    cg.add(sel.set_initial_index(CONTENT_OPTIONS.index(conf[CONF_INITIAL_OPTION])))
    cg.add(content.set_source_select(idx, sel))
    t = await text.new_text(tconf[CONF_DASHBOARD_URL], min_length=0, max_length=CONTENT_URL_MAX)
    cg.add(t.set_content(content, idx))
    cg.add(content.set_url_text(idx, t))
    for key, (kind, mn, mx, _initial, _unit, _icon) in CONTENT_NUMBERS.items():
        nconf = tconf[key]
        n = await number.new_number(nconf, min_value=mn, max_value=mx, step=1)
        cg.add(n.set_content(content, idx, kind))
        cg.add(n.set_initial_value(nconf[CONF_INITIAL_VALUE]))
        cg.add(content.set_number(idx, kind, n))
    sw = await switch.new_switch(tconf[CONF_SKIP_UNCHANGED])
    cg.add(sw.set_content(content, idx))
    cg.add(content.set_skip_switch(idx, sw))
    b = await button.new_button(tconf[CONF_RENDER_DASHBOARD])
    cg.add(b.set_content(content, idx))
    ts = await text_sensor.new_text_sensor(tconf[CONF_DASHBOARD_STATUS])
    cg.add(content.set_status_text_sensor(idx, ts))
