# SPDX-License-Identifier: GPL-3.0-or-later
"""Migration from slot mode (design decision 4).

1. Config flow, controller in slot mode with `slot_export: true`: `bwry22_slot_export` -> `slot` x N ->
   `slot_export_done`; the slots are saved in the entry (moved to the store on setup).
2. The user switches the controller YAML to `mode: bridge`; the controller imports its slot table
   (`origin_slot` 1-16 in `node`/`adopted`).
3. On the first sync, a display device created for an EUI with `origin_slot` gets the saved settings of that slot
   (name, text lines, accent, interval, NFC record, taps, automatic update). Without a saved export the device gets
   defaults and a name derived from the EUI.
"""
from __future__ import annotations

import asyncio
import logging
from typing import Any

from homeassistant.core import Event, HomeAssistant, callback

from . import const
from .bridge import BridgeError
from .const import (ACTION_SLOT_EXPORT, CONTENT_SOURCES as SOURCES, ERR_NO_RESPONSE, ERR_NOT_CONNECTED, EVENT_PREFIX, EVENTS,
                    PERIOD_MAX, PROTO)
from .transport import esphome_device_id, esphome_has_action, esphome_prefix

_LOGGER = logging.getLogger(__name__)

EXPORT_TIMEOUT = const.CALL_TIMEOUT
ACCENTS = ("red", "yellow", "black")


async def async_collect_slot_export(hass: HomeAssistant, esphome_entry_id: str) -> dict[str, dict[str, str]]:
    """Call `bwry22_slot_export` and collect the `slot` events until `slot_export_done` (slot number -> fields)."""
    if not esphome_has_action(hass, esphome_entry_id, ACTION_SLOT_EXPORT):
        raise BridgeError(ERR_NOT_CONNECTED, ACTION_SLOT_EXPORT)
    device_id = esphome_device_id(hass, esphome_entry_id)
    slots: dict[str, dict[str, str]] = {}
    done: asyncio.Future[int] = hass.loop.create_future()

    @callback
    def _on_event(event: Event) -> None:
        if event.data.get("device_id") != device_id or str(event.data.get("proto", "")) != str(PROTO):
            return
        name = event.event_type.removeprefix(EVENT_PREFIX)
        if name == "slot":
            fields = {k: str(event.data[k]) for k in ("eui", *EVENTS["slot"]) if k in event.data}
            if fields.get("slot"):
                slots[fields["slot"]] = fields
        elif name == "slot_export_done" and not done.done():
            done.set_result(int(event.data.get("count", 0) or 0))

    unsubs = [hass.bus.async_listen(EVENT_PREFIX + "slot", _on_event),
              hass.bus.async_listen(EVENT_PREFIX + "slot_export_done", _on_event)]
    try:
        await hass.services.async_call(const.ESPHOME_DOMAIN,
                                       f"{esphome_prefix(hass, esphome_entry_id)}_{const.ACTION_PREFIX}"
                                       f"{ACTION_SLOT_EXPORT}", {}, blocking=True)
        async with asyncio.timeout(EXPORT_TIMEOUT):
            count = await done
    except TimeoutError as err:
        raise BridgeError(ERR_NO_RESPONSE, ACTION_SLOT_EXPORT) from err
    finally:
        for unsub in unsubs:
            unsub()
    if count != len(slots):
        _LOGGER.warning("slot export: %s slots announced, %s received", count, len(slots))
    return slots


def _int(raw: Any, default: int = 0) -> int:
    try:
        return int(str(raw))
    except (TypeError, ValueError):
        return default


def slot_settings(slot: dict[str, str]) -> dict[str, Any]:
    """Store changes (Bwry22Store.update_node kwargs) from one exported slot."""
    changes: dict[str, Any] = {
        "content": {"source": "text", "line1": slot.get("line1", ""), "line2": slot.get("line2", ""),
                    "line3": slot.get("line3", ""),
                    "accent": slot.get("accent") if slot.get("accent") in ACCENTS else "red"},
        "auto_update": slot.get("auto_update") == "1",
        "origin_slot": _int(slot.get("slot")),
        "migrated": True,
    }
    # content pipeline of the controller (content_sources:): source, image URL, refresh period; absent in exports of
    # older components -> the defaults (text, "", 0) stay
    if slot.get("source") in SOURCES:
        changes["content"]["source"] = slot["source"]
    if slot.get("url"):
        changes["content"]["url"] = slot["url"]
    period = _int(slot.get("period"), -1)
    if 0 <= period <= PERIOD_MAX:
        changes["content"]["period"] = period
    if slot.get("name"):
        changes["name"] = slot["name"]
    interval = _int(slot.get("interval"))
    if const.INTERVAL_MIN <= interval <= const.INTERVAL_MAX:
        changes["interval"] = interval
    mode = _int(slot.get("nfc_mode"))
    if 0 <= mode <= 3:
        changes["nfc"] = {"mode": mode, "url": slot.get("nfc_url", "") if mode == 3 else ""}
    if slot.get("tap") in ("0", "1"):
        changes["tap"] = slot["tap"] == "1"
    return changes
