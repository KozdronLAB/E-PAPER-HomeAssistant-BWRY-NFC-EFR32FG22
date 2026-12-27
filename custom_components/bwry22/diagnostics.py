# SPDX-License-Identifier: GPL-3.0-or-later
"""Diagnostics of the controller entry and of one display, with redaction.

Redacted: keys/passwords/tokens, credentials and token-like query values in URLs, the own URL of the NFC record and
the NFC state payload. Frames are reduced to their CRC.
"""
from __future__ import annotations

import time
from typing import Any
from urllib.parse import parse_qsl, urlencode, urlsplit, urlunsplit

from homeassistant.components.diagnostics import REDACTED, async_redact_data
from homeassistant.core import HomeAssistant
from homeassistant.helpers import device_registry as dr

from . import Bwry22ConfigEntry
from .const import DOMAIN, PROTO

# keys whose values are always hidden, wherever they appear
TO_REDACT = {
    "api_key", "encryption_key", "noise_psk", "password", "token", "access_token", "secret",
    "nfc_url", "nfc_state",  # slot export
    "state",  # NFC state payload (bwry22_set_nfc `state`)
}
_SENSITIVE_QUERY = ("token", "key", "auth", "pass", "secret", "sig", "code", "session", "jwt")


def redact_url(url: Any) -> Any:
    """Keep scheme/host/path of a URL; hide user:password and token-like query values."""
    if not isinstance(url, str) or not url:
        return url
    try:
        parts = urlsplit(url)
    except ValueError:
        return REDACTED
    netloc = parts.netloc
    if "@" in netloc:
        netloc = f"{REDACTED}@{netloc.rsplit('@', 1)[1]}"
    query = urlencode([(k, REDACTED if any(s in k.lower() for s in _SENSITIVE_QUERY) else v)
                       for k, v in parse_qsl(parts.query, keep_blank_values=True)], safe="*")
    return urlunsplit((parts.scheme, netloc, parts.path, query, REDACTED if parts.fragment else ""))


def _settings(raw: dict[str, Any]) -> dict[str, Any]:
    """Stored settings of a display: content URL sanitised, NFC URL hidden."""
    out = async_redact_data(raw, TO_REDACT)
    if isinstance(out.get("content"), dict):
        out["content"] = {**out["content"], "url": redact_url(out["content"].get("url"))}
    if isinstance(out.get("nfc"), dict) and out["nfc"].get("url"):
        out["nfc"] = {**out["nfc"], "url": REDACTED}
    return out


def _events(events: list[tuple[float, str, dict[str, str]]], eui: str | None = None) -> list[dict[str, Any]]:
    return [{"age_s": round(time.time() - ts, 1), "event": name, **async_redact_data(data, TO_REDACT)}
            for ts, name, data in events if eui is None or data.get("eui") == eui]


def _node(coord: Any, eui: str) -> dict[str, Any]:
    frame = coord.store.frame(eui)
    last = coord.last_checkin.get(eui)
    return {
        "eui": eui,
        "table": coord.nodes.get(eui),
        "settings": _settings(coord.store.node(eui)),
        "checkins_since_start": coord.checkins.get(eui, 0),
        "last_checkin_age_s": round(time.time() - last, 1) if last else None,
        "expected_crc": coord.expected_crc.get(eui),
        "stored_frame_crc": frame[0] if frame else None,
        "content_status": coord.frames.status.get(eui),
        "nfc_status": coord.nfc_status.get(eui),
    }


async def async_get_config_entry_diagnostics(hass: HomeAssistant, entry: Bwry22ConfigEntry) -> dict[str, Any]:
    """Coordinator: connection, sync state, table, settings, counters, recent events."""
    coord = entry.runtime_data
    euis = sorted(set(coord.nodes) | set(coord.store.data["nodes"]))
    return {
        "entry": {"title": entry.title, "unique_id": entry.unique_id, "data": async_redact_data(dict(entry.data),
                                                                                                 TO_REDACT)},
        "proto": PROTO,
        "transport": coord.transport.diagnostics(),
        "state": {"connected": coord.connected, "synced": coord.synced, "incompatible": coord.incompatible,
                  "sync_pending": coord.sync_pending, "sync_count": coord.sync_count,
                  "sync_timeouts": coord.sync_timeouts, "last_seq": coord.last_seq, "pairing": coord.pairing,
                  "offline_since_s": round(time.time() - coord.offline_since, 1) if coord.offline_since else None},
        "coordinator": coord.controller,
        "frames": coord.frames.diagnostics(),
        "displays": [_node(coord, eui) for eui in euis],
        "ignored": coord.store.ignored,
        "slot_export": {k: async_redact_data(v, TO_REDACT) for k, v in coord.store.slot_export.items()},
        "recent_events": _events(coord.recent_events),
    }


async def async_get_device_diagnostics(hass: HomeAssistant, entry: Bwry22ConfigEntry,
                                       device: dr.DeviceEntry) -> dict[str, Any]:
    """One display (or the coordinator device: the entry diagnostics)."""
    coord = entry.runtime_data
    euis = [ident for dom, ident in device.identifiers if dom == DOMAIN]
    if not euis or (DOMAIN, euis[0]) == coord.controller_identifier:
        return await async_get_config_entry_diagnostics(hass, entry)
    eui = euis[0]
    return {
        "device": {"name": device.name, "name_by_user": device.name_by_user, "sw_version": device.sw_version},
        "coordinator_connected": coord.connected,
        **_node(coord, eui),
        "recent_events": _events(coord.recent_events, eui),
    }
