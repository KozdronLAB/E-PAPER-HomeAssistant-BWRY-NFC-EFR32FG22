# SPDX-License-Identifier: GPL-3.0-or-later
"""Path S transport: actions/events of the controller through the HA ESPHome integration (no second API client).

Actions are HA services `esphome.<device>_bwry22_<action>`; the prefix comes from the ESPHome entry's
`device_info` and is computed on every use (a renamed device gets a new prefix after reconnect). Events are HA bus
events `esphome.bwry22_<event>`; only those with the `device_id` of the selected controller are passed on.
"""
from __future__ import annotations

from collections.abc import Callable
from datetime import timedelta
import logging
from typing import Any

from homeassistant.const import EVENT_SERVICE_REGISTERED, EVENT_SERVICE_REMOVED
from homeassistant.core import Event, HomeAssistant, callback
from homeassistant.helpers import device_registry as dr
from homeassistant.helpers.event import async_track_time_interval

from .const import ACTION_PREFIX, ESPHOME_DOMAIN, EVENT_PREFIX, EVENTS, POLL_INTERVAL

_LOGGER = logging.getLogger(__name__)

OnEvent = Callable[[str, dict[str, str]], None]
OnConn = Callable[[bool], None]


def esphome_prefix(hass: HomeAssistant, esphome_entry_id: str) -> str | None:
    """Service prefix of an ESPHome entry (`<device name with _>`), None when it never connected."""
    entry = hass.config_entries.async_get_entry(esphome_entry_id)
    rt = getattr(entry, "runtime_data", None) if entry else None
    info = getattr(rt, "device_info", None)
    name = getattr(info, "name", None)
    return name.replace("-", "_") if name else None


def esphome_has_action(hass: HomeAssistant, esphome_entry_id: str, action: str) -> bool:
    prefix = esphome_prefix(hass, esphome_entry_id)
    return bool(prefix) and hass.services.has_service(ESPHOME_DOMAIN, f"{prefix}_{ACTION_PREFIX}{action}")


def esphome_device_id(hass: HomeAssistant, esphome_entry_id: str) -> str | None:
    """Main device of the ESPHome entry (the one without a parent device)."""
    reg = dr.async_get(hass)
    devices = dr.async_entries_for_config_entry(reg, esphome_entry_id)
    main = [d for d in devices if d.via_device_id is None] or devices
    return main[0].id if main else None


class ServiceTransport:
    """Calls controller actions and receives its events through the ESPHome integration."""

    def __init__(self, hass: HomeAssistant, esphome_entry_id: str, on_event: OnEvent, on_conn: OnConn) -> None:
        self.hass = hass
        self.esphome_entry_id = esphome_entry_id
        self._on_event = on_event
        self._on_conn = on_conn
        self.connected = False
        self._device_id: str | None = None
        self._unsubs: list[Callable[[], None]] = []

    # ------------------------------------------------------------ state
    def _runtime(self) -> Any:
        entry = self.hass.config_entries.async_get_entry(self.esphome_entry_id)
        return getattr(entry, "runtime_data", None) if entry else None

    @property
    def prefix(self) -> str | None:
        return esphome_prefix(self.hass, self.esphome_entry_id)

    @property
    def device_id(self) -> str | None:
        if self._device_id is None:
            self._device_id = esphome_device_id(self.hass, self.esphome_entry_id)
        return self._device_id

    def has_action(self, action: str) -> bool:
        return esphome_has_action(self.hass, self.esphome_entry_id, action)

    # ------------------------------------------------------------ lifecycle
    async def async_start(self) -> None:
        for name in EVENTS:
            self._unsubs.append(self.hass.bus.async_listen(EVENT_PREFIX + name, self._on_bus))
        for ev in (EVENT_SERVICE_REGISTERED, EVENT_SERVICE_REMOVED):
            self._unsubs.append(self.hass.bus.async_listen(ev, self._on_service_change))
        self._unsubs.append(async_track_time_interval(self.hass, self._poll, timedelta(seconds=POLL_INTERVAL)))
        self._poll()

    async def async_stop(self) -> None:
        for unsub in self._unsubs:
            unsub()
        self._unsubs.clear()

    @callback
    def _on_service_change(self, event: Event) -> None:
        if event.data.get("domain") == ESPHOME_DOMAIN:
            self._poll()

    @callback
    def _poll(self, *_: Any) -> None:
        rt = self._runtime()
        up = bool(rt is not None and getattr(rt, "available", False) and self.has_action("sync"))
        if up != self.connected:
            self.connected = up
            if up:
                self._device_id = None  # re-read after (re)connection
            _LOGGER.debug("coordinator %s %s", self.esphome_entry_id, "connected" if up else "disconnected")
            self._on_conn(up)

    @callback
    def _on_bus(self, event: Event) -> None:
        dev = self.device_id
        if dev is None or event.data.get("device_id") != dev:
            return
        data = {k: str(v) for k, v in event.data.items() if k != "device_id"}
        self._on_event(event.event_type.removeprefix(EVENT_PREFIX), data)

    # ------------------------------------------------------------ actions
    async def async_call(self, action: str, **data: Any) -> None:
        """Fire-and-forget action (the result arrives as an event)."""
        await self.hass.services.async_call(
            ESPHOME_DOMAIN, f"{self.prefix}_{ACTION_PREFIX}{action}", data, blocking=True)

    def diagnostics(self) -> dict[str, Any]:
        return {"esphome_entry_id": self.esphome_entry_id, "service_prefix": self.prefix,
                "connected": self.connected, "device_id": self.device_id}
