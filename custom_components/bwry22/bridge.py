# SPDX-License-Identifier: GPL-3.0-or-later
"""Bridge coordinator: event sequence, full sync, in-memory table, actions awaiting their confirmation event.

Contract `proto: 1` (docs/deweloper/kontrakt-mostu.md): actions have no response; the result is a confirmation
event correlated by `eui` (+ `cmd`) or an `error` event with `cmd` and `reason`. A gap or drop in `seq` means a lost
event or a controller restart -> full sync (`sync` with a new nonce, `node` x N, `sync_done`).
"""
from __future__ import annotations

import asyncio
from collections.abc import Callable
import logging
import secrets
import time
from typing import Any

from homeassistant.config_entries import SOURCE_INTEGRATION_DISCOVERY, ConfigEntry
from homeassistant.core import CALLBACK_TYPE, HomeAssistant, callback
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers import device_registry as dr, discovery_flow, issue_registry as ir
from homeassistant.helpers.event import async_call_later

from . import const
from .const import (
    CONFIRMATIONS,
    DOMAIN,
    ERR_INCOMPATIBLE,
    ERR_NO_RESPONSE,
    ERR_NOT_CONNECTED,
    EVENT_BUS,
    EVENTS,
    ISSUE_INCOMPATIBLE,
    ISSUE_NO_EVENTS,
    ISSUE_OFFLINE,
    ISSUE_ORPHAN,
    ISSUE_TABLE_FULL,
    MANUFACTURER,
    MIGRATION_DOC_URL,
    MODEL_CONTROLLER,
    MODEL_NODE,
    PROTO,
    TRIGGER_TAPPED,
)
from .frames import FrameManager
from .store import Bwry22Store
from .transport import ServiceTransport

_LOGGER = logging.getLogger(__name__)

# module-level so tests can shorten them
CALL_TIMEOUT = const.CALL_TIMEOUT
SYNC_TIMEOUT = const.SYNC_TIMEOUT
OFFLINE_REPAIR_DELAY = const.OFFLINE_REPAIR_DELAY


class BridgeError(HomeAssistantError):
    """Action rejected by the controller (`error` event) or not confirmed; `reason` = contract code."""

    def __init__(self, reason: str, cmd: str = "") -> None:
        super().__init__(f"{cmd or 'bwry22'}: {reason}", translation_domain=DOMAIN, translation_key="bridge_error",
                         translation_placeholders={"reason": reason, "cmd": cmd})
        self.reason = reason
        self.cmd = cmd


# NFC_DONE result codes (docs/protocol-v1.md) -> NFC status
NFC_RESULTS = {0: "written", 1: "unchanged", 2: "crc_error", 3: "timeout", 4: "rate_limited", 5: "no_tag",
               6: "i2c_error", 7: "verify_failed", 8: "bad_record", 9: "low_battery", 10: "supply_fault"}


def default_name(eui: str) -> str:
    return f"E-paper {eui[-6:].upper()}"


class _Waiter:
    __slots__ = ("action", "eui", "event", "cmd", "future")

    def __init__(self, action: str, eui: str, event: str, cmd: str | None, future: asyncio.Future) -> None:
        self.action, self.eui, self.event, self.cmd, self.future = action, eui, event, cmd, future


class BridgeCoordinator:
    """State of one controller (config entry) and the only place that talks to its transport."""

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry, store: Bwry22Store,
                 esphome_entry_id: str) -> None:
        self.hass = hass
        self.entry = entry
        self.store = store
        self.transport = ServiceTransport(hass, esphome_entry_id, self._on_event, self._on_conn)
        self.nodes: dict[str, dict[str, str]] = {}  # controller table: eui -> last node/checkin fields
        self.last_checkin: dict[str, float] = {}  # eui -> monotonic-free wall time of the last checkin
        self.controller: dict[str, str] = {}  # last sync_done fields
        self.synced = False
        self.incompatible = False
        self.pairing: bool | None = None
        self.last_seq: int | None = None
        self.sync_count = 0
        self.sync_timeouts = 0
        self.recent_events: list[tuple[float, str, dict[str, str]]] = []
        self._sync_nonce: int | None = None
        self._sync_nodes: dict[str, dict[str, str]] = {}
        self._sync_timer: CALLBACK_TYPE | None = None
        self._offline_timer: CALLBACK_TYPE | None = None
        self.offline_since: float | None = None
        self._waiters: list[_Waiter] = []
        self._removing: set[str] = set()
        self._adopting_flow: dict[str, str] = {}  # eui -> discovery flow that is adopting it
        self._announced: set[str] = set()  # displays whose entities were offered to the platforms
        self._node_listeners: list[Callable[[str], None]] = []
        self.checkins: dict[str, int] = {}  # eui -> checkins received since start
        self.expected_crc: dict[str, str] = {}  # eui -> CRC of the frame that should be on the screen
        self.frames = FrameManager(self)
        self.nfc_status: dict[str, str] = {}  # eui -> last NFC record result
        self._listeners: list[Callable[[], None]] = []
        self._event_listeners: list[Callable[[str, str, dict[str, str]], None]] = []

    # ------------------------------------------------------------ lifecycle
    @property
    def connected(self) -> bool:
        return self.transport.connected

    @property
    def available(self) -> bool:
        return self.connected and self.synced and not self.incompatible

    async def async_start(self) -> None:
        self.frames.start()
        await self.transport.async_start()  # first poll -> connected -> _on_conn -> sync
        if not self.connected:
            self._start_offline_timer()

    async def async_stop(self) -> None:
        await self.frames.async_stop()
        await self.transport.async_stop()
        self._cancel_sync_timer()
        self._cancel_offline_timer()
        for w in self._waiters:
            if not w.future.done():
                w.future.set_exception(BridgeError(ERR_NOT_CONNECTED, w.action))
        self._waiters.clear()

    # ------------------------------------------------------------ listeners
    @callback
    def async_add_listener(self, cb: Callable[[], None]) -> Callable[[], None]:
        """State change of the controller or any display (entities re-read their state)."""
        self._listeners.append(cb)
        return lambda: self._listeners.remove(cb)

    @callback
    def async_add_event_listener(self, cb: Callable[[str, str, dict[str, str]], None]) -> Callable[[], None]:
        """Every accepted event: cb(name, eui, data)."""
        self._event_listeners.append(cb)
        return lambda: self._event_listeners.remove(cb)

    @callback
    def async_add_node_listener(self, cb: Callable[[str], None]) -> Callable[[], None]:
        """New display device (in this run): cb(eui) creates its entities; called now for known ones."""
        self._node_listeners.append(cb)
        for eui in list(self._announced):
            cb(eui)
        return lambda: self._node_listeners.remove(cb)

    def _forget(self, eui: str) -> None:
        self._announced.discard(eui)
        self.checkins.pop(eui, None)
        self.last_checkin.pop(eui, None)
        self.expected_crc.pop(eui, None)
        self.nfc_status.pop(eui, None)
        self.frames.async_forget(eui)

    @callback
    def async_notify(self) -> None:
        self._notify()

    @callback
    def _notify(self) -> None:
        for cb in list(self._listeners):
            cb()

    # ------------------------------------------------------------ connection and sync
    @callback
    def _on_conn(self, up: bool) -> None:
        if up:
            self.last_seq = None
            self._cancel_offline_timer()  # the repair itself disappears after a successful sync
            self.async_request_sync(force=True)
        else:
            self.synced = False
            self._cancel_sync_timer()
            ir.async_delete_issue(self.hass, DOMAIN, ISSUE_NO_EVENTS.format(self.entry.entry_id))
            self._start_offline_timer()
            for w in self._waiters:
                if not w.future.done():
                    w.future.set_exception(BridgeError(ERR_NOT_CONNECTED, w.action))
        self._notify()

    def _cancel_sync_timer(self) -> None:
        if self._sync_timer is not None:
            self._sync_timer()
            self._sync_timer = None

    def _start_offline_timer(self) -> None:
        self._cancel_offline_timer()
        self.offline_since = time.time()
        self._offline_timer = async_call_later(self.hass, OFFLINE_REPAIR_DELAY, self._on_offline_timeout)

    def _cancel_offline_timer(self) -> None:
        if self._offline_timer is not None:
            self._offline_timer()
            self._offline_timer = None

    @callback
    def _on_offline_timeout(self, _now: Any) -> None:
        self._offline_timer = None
        if self.connected:
            return
        rt = self.transport._runtime()  # noqa: SLF001
        # ESPHome device online but without the bridge actions = YAML still in slot mode (migration step 3 missing)
        key = "controller_not_bridge" if rt is not None and getattr(rt, "available", False) else "controller_offline"
        ir.async_create_issue(self.hass, DOMAIN, ISSUE_OFFLINE.format(self.entry.entry_id), is_fixable=False,
                              severity=ir.IssueSeverity.WARNING, translation_key=key,
                              translation_placeholders={"name": self.entry.title,
                                                        "minutes": str(int(OFFLINE_REPAIR_DELAY // 60)),
                                                        "migration_url": MIGRATION_DOC_URL})

    @callback
    def async_request_sync(self, force: bool = False) -> None:
        """Start a full sync with a new nonce (a running one is superseded: its sync_done is ignored).

        `force` (start, reconnection) also probes a controller that reported another `proto`.
        """
        if not self.connected or (self.incompatible and not force):
            return
        self._sync_nonce = secrets.randbelow(2**31 - 1) + 1
        self._sync_nodes = {}
        self._cancel_sync_timer()
        self._sync_timer = async_call_later(self.hass, SYNC_TIMEOUT, self._on_sync_timeout)
        self.hass.async_create_task(self._send_sync(self._sync_nonce), eager_start=True)

    async def _send_sync(self, nonce: int) -> None:
        try:
            await self.transport.async_call("sync", nonce=nonce)
        except HomeAssistantError as err:
            _LOGGER.debug("sync call failed: %s", err)

    @callback
    def _on_sync_timeout(self, _now: Any) -> None:
        self._sync_timer = None
        self.sync_timeouts += 1
        _LOGGER.warning("no sync_done within %s s from coordinator %s", SYNC_TIMEOUT, self.entry.title)
        if self.connected and not self.incompatible:
            # connected, actions accepted, but no events arrive (e.g. "allow service calls"/events not delivered)
            ir.async_create_issue(self.hass, DOMAIN, ISSUE_NO_EVENTS.format(self.entry.entry_id), is_fixable=False,
                                  severity=ir.IssueSeverity.ERROR, translation_key="no_events",
                                  translation_placeholders={"name": self.entry.title,
                                                            "seconds": str(int(SYNC_TIMEOUT))})
        self._notify()
        self.async_request_sync()

    @property
    def sync_pending(self) -> bool:
        return self._sync_timer is not None

    # ------------------------------------------------------------ events
    @callback
    def _on_event(self, name: str, data: dict[str, str]) -> None:
        if name not in EVENTS:
            return
        if data.get("proto") != str(PROTO):
            self._set_incompatible(True, data.get("proto", "?"))
            return
        if self.incompatible and name == "sync_done":
            self._set_incompatible(False)
        self.recent_events = [*self.recent_events[-49:], (time.time(), name, data)]
        try:
            seq = int(data.get("seq", ""))
        except ValueError:
            seq = None
        if seq is not None:
            last = self.last_seq
            self.last_seq = seq
            if last is not None and seq != last + 1:
                _LOGGER.debug("seq %s after %s -> sync", seq, last)
                self.async_request_sync()
        eui = data.get("eui", "")
        handler = getattr(self, f"_ev_{name}", None)
        if handler is not None:
            handler(eui, data)
        self._resolve(name, eui, data)
        for cb in list(self._event_listeners):
            cb(name, eui, data)
        self._notify()

    def _fields(self, name: str, data: dict[str, str]) -> dict[str, str]:
        return {k: data[k] for k in EVENTS[name] if k in data}

    def _ev_node(self, eui: str, data: dict[str, str]) -> None:
        if not eui:
            return
        fields = self._fields("node", data)
        if self._sync_nonce is not None:
            self._sync_nodes[eui] = fields
        if eui in self.nodes:
            self.nodes[eui].update(fields)

    def _ev_sync_done(self, eui: str, data: dict[str, str]) -> None:
        if data.get("nonce") != str(self._sync_nonce):
            return  # stale series of a superseded sync
        self._cancel_sync_timer()
        self._sync_nonce = None
        self.controller = self._fields("sync_done", data)
        now = time.time()
        for node_eui, fields in self._sync_nodes.items():
            try:
                seen = int(fields.get("last_seen_s", "-1"))
            except ValueError:
                seen = -1
            if seen >= 0:
                self.last_checkin[node_eui] = now - seen
        self.nodes = self._sync_nodes
        self._sync_nodes = {}
        self.synced = True
        self.sync_count += 1
        self.sync_timeouts = 0
        self.offline_since = None
        ir.async_delete_issue(self.hass, DOMAIN, ISSUE_NO_EVENTS.format(self.entry.entry_id))
        ir.async_delete_issue(self.hass, DOMAIN, ISSUE_OFFLINE.format(self.entry.entry_id))
        self._update_table_full_issue(self.controller.get("table_full") == "1")
        self._reconcile_devices()

    def _ev_checkin(self, eui: str, data: dict[str, str]) -> None:
        if eui not in self.nodes:
            if self.synced:
                self.async_request_sync()  # table changed behind our back
            return
        self.nodes[eui].update(self._fields("checkin", data))
        self.nodes[eui]["last_seen_s"] = "0"
        self.last_checkin[eui] = time.time()
        self.checkins[eui] = self.checkins.get(eui, 0) + 1
        if self.store.node(eui)["tap"] is None and int(self.nodes[eui].get("fw", "0") or 0) >= 8:
            # first check-in of firmware with taps: report taps by default (decision 3)
            self.store.update_node(eui, tap=True)
            self.entry.async_create_background_task(self.hass, self._enable_taps(eui), f"bwry22 taps {eui}")

    def _ev_discovered(self, eui: str, data: dict[str, str]) -> None:
        if not eui or eui in self.nodes or eui in self.store.ignored:
            return
        discovery_flow.async_create_flow(
            self.hass, DOMAIN, context={"source": SOURCE_INTEGRATION_DISCOVERY},
            data={"eui": eui, "fw": data.get("fw", ""), "rssi": data.get("rssi", ""), "entry_id": self.entry.entry_id})

    def _ev_adopted(self, eui: str, data: dict[str, str]) -> None:
        origin = data.get("origin_slot", "0")
        node = self.nodes.setdefault(eui, {"origin_slot": origin, "interval": "0", "fw": "0"})
        node["origin_slot"] = origin
        if self.controller:
            self.controller["count"] = str(len(self.nodes))
            self.controller["gen"] = data.get("gen", self.controller.get("gen", "0"))
        self.async_ensure_device(eui)
        # a pending "discovered" notification for this display is obsolete now
        for flow in self.hass.config_entries.flow.async_progress_by_handler(DOMAIN, match_context={"unique_id": eui}):
            if flow["context"].get("source") == SOURCE_INTEGRATION_DISCOVERY and flow["step_id"] == "confirm" and \
                    flow["flow_id"] != self._adopting_flow.get(eui):
                self.hass.config_entries.flow.async_abort(flow["flow_id"])

    def _ev_removed(self, eui: str, data: dict[str, str]) -> None:
        self.nodes.pop(eui, None)
        self._forget(eui)
        if self.controller:
            self.controller["count"] = str(len(self.nodes))
            self.controller["gen"] = data.get("gen", self.controller.get("gen", "0"))
            if len(self.nodes) < int(self.controller.get("max_nodes", "0") or 0):
                self.controller["table_full"] = "0"
                self._update_table_full_issue(False)
        if eui not in self._removing:
            # removed outside HA (e.g. developer tools): the controller table is the source of truth
            reg = dr.async_get(self.hass)
            if dev := reg.async_get_device_by_identifier((DOMAIN, eui), self.entry.entry_id):
                reg.async_remove_device(dev.id)
            self.store.remove_node(eui)

    def _ev_nfc_done(self, eui: str, data: dict[str, str]) -> None:
        try:
            result = int(data.get("result", ""))
        except ValueError:
            result = -1
        self.nfc_status[eui] = NFC_RESULTS.get(result, "error")

    def _ev_tap(self, eui: str, data: dict[str, str]) -> None:
        if eui not in self.nodes:
            return
        dev = dr.async_get(self.hass).async_get_device_by_identifier((DOMAIN, eui), self.entry.entry_id)
        if dev is None:
            return
        self.hass.bus.async_fire(EVENT_BUS, {"device_id": dev.id, "eui": eui, "type": TRIGGER_TAPPED,
                                             "kind": data.get("kind", "tap"), "count": data.get("count", "")})

    def _ev_pairing(self, eui: str, data: dict[str, str]) -> None:
        self.pairing = data.get("enable") == "1"

    # ------------------------------------------------------------ actions with confirmation
    @callback
    def _resolve(self, name: str, eui: str, data: dict[str, str]) -> None:
        for w in list(self._waiters):
            if w.future.done():
                continue
            if name == "error":
                if data.get("cmd") == w.action and eui == w.eui:
                    w.future.set_exception(BridgeError(data.get("reason", "?"), w.action))
            elif name == w.event and eui == w.eui and (w.cmd is None or data.get("cmd") == w.cmd):
                w.future.set_result(data)

    async def async_call(self, action: str, **args: Any) -> dict[str, str]:
        """Run an action and wait for its confirmation event; BridgeError on `error`, timeout or no connection."""
        if self.incompatible:
            raise BridgeError(ERR_INCOMPATIBLE, action)
        if not self.connected:
            raise BridgeError(ERR_NOT_CONNECTED, action)
        event, cmd = CONFIRMATIONS[action]
        waiter = _Waiter(action, str(args.get("eui", "")), event, cmd, self.hass.loop.create_future())
        self._waiters.append(waiter)
        try:
            await self.transport.async_call(action, **args)
            async with asyncio.timeout(CALL_TIMEOUT):
                return await waiter.future
        except TimeoutError as err:
            _LOGGER.warning("%s %s: no confirmation within %s s", action, waiter.eui, CALL_TIMEOUT)
            raise BridgeError(ERR_NO_RESPONSE, action) from err
        except BridgeError as err:
            _LOGGER.warning("%s %s rejected by the coordinator: %s", action, waiter.eui, err.reason)
            raise
        finally:
            self._waiters.remove(waiter)

    # ------------------------------------------------------------ devices
    @property
    def controller_identifier(self) -> tuple[str, str]:
        return (DOMAIN, f"controller_{self.entry.unique_id}")

    @callback
    def async_ensure_controller_device(self) -> dr.DeviceEntry:
        """Controller device of this entry, below the ESPHome device (a device has one config entry)."""
        reg = dr.async_get(self.hass)
        kwargs: dict[str, Any] = {}
        if reg.async_get_device_by_identifier(self.controller_identifier, self.entry.entry_id) is None:
            kwargs["name"] = self.entry.title
        dev = reg.async_get_or_create(config_entry_id=self.entry.entry_id, identifiers={self.controller_identifier},
                                      manufacturer=MANUFACTURER, model=MODEL_CONTROLLER, **kwargs)
        esp = self.transport.device_id
        if esp and dev.via_device_id != esp:
            dev = reg.async_update_device(dev.id, via_device_id=esp) or dev
        return dev

    @callback
    def async_ensure_device(self, eui: str) -> dr.DeviceEntry:
        """Device of a display in the table (created with stored or default settings)."""
        reg = dr.async_get(self.hass)
        existing = reg.async_get_device_by_identifier((DOMAIN, eui), self.entry.entry_id)
        migrated = False
        if existing is None and not self.store.has_node(eui):
            origin = int(self.nodes.get(eui, {}).get("origin_slot", "0") or 0)
            slot = self.store.slot_export.get(str(origin)) if origin else None
            if slot and slot.get("eui", eui) in ("", eui):
                from .migration import slot_settings  # noqa: PLC0415 - migration imports this module

                self.store.update_node(eui, **slot_settings(slot))
                migrated = True
        settings = self.store.node(eui)
        kwargs: dict[str, Any] = {}
        if existing is None:
            kwargs["name"] = settings["name"] or default_name(eui)
            if not self.store.has_node(eui):
                self.store.update_node(eui, origin_slot=int(self.nodes.get(eui, {}).get("origin_slot", "0") or 0))
        fw = self.nodes.get(eui, {}).get("fw")
        if fw and fw != "0":
            kwargs["sw_version"] = f"0x{int(fw):04x}"
        dev = reg.async_get_or_create(config_entry_id=self.entry.entry_id, identifiers={(DOMAIN, eui)},
                                      manufacturer=MANUFACTURER, model=MODEL_NODE, serial_number=eui, **kwargs)
        ctrl = self.async_ensure_controller_device().id
        if dev.via_device_id != ctrl:
            dev = reg.async_update_device(dev.id, via_device_id=ctrl) or dev
        ir.async_delete_issue(self.hass, DOMAIN, ISSUE_ORPHAN.format(self.entry.entry_id, eui))
        if eui not in self._announced:
            self._announced.add(eui)
            if (frame := self.store.frame(eui)) is not None:
                self.expected_crc.setdefault(eui, frame[0])
            self.frames.async_schedule(eui)
            for cb in list(self._node_listeners):
                cb(eui)
        if migrated:
            self.entry.async_create_background_task(self.hass, self._apply_migrated(eui), f"bwry22 migrate {eui}")
        return dev

    async def _apply_migrated(self, eui: str) -> None:
        """Push the settings taken over from a slot (interval, images, taps) and draw the HA content."""
        settings = self.store.node(eui)
        try:
            await self.async_call("set_node", eui=eui, interval=int(settings["interval"] or 0), image=1,
                                  auto_update=int(bool(settings["auto_update"])))
            if settings["tap"] is not None and int(self.nodes.get(eui, {}).get("fw", "0") or 0) >= 8:
                await self.async_call("set_tap", eui=eui, enable=int(bool(settings["tap"])), feedback=-1)
        except BridgeError as err:
            _LOGGER.warning("migrated settings of %s not applied: %s", eui, err.reason)
        self.frames.async_request_refresh(eui, manual=False)

    def node_devices(self) -> dict[str, dr.DeviceEntry]:
        """Display devices of this entry: eui -> device."""
        reg = dr.async_get(self.hass)
        out = {}
        for dev in dr.async_entries_for_config_entry(reg, self.entry.entry_id):
            for dom, ident in dev.identifiers:
                if dom == DOMAIN and not ident.startswith("controller_"):
                    out[ident] = dev
        return out

    @callback
    def _reconcile_devices(self) -> None:
        devices = self.node_devices()
        for eui in self.nodes:
            self.async_ensure_device(eui)
        for eui in devices.keys() - self.nodes.keys() - {self.controller_identifier[1]}:
            ir.async_create_issue(
                self.hass, DOMAIN, ISSUE_ORPHAN.format(self.entry.entry_id, eui), is_fixable=True,
                severity=ir.IssueSeverity.WARNING, translation_key="orphan_device",
                data={"entry_id": self.entry.entry_id, "eui": eui},
                translation_placeholders={"eui": eui, "name": devices[eui].name_by_user or devices[eui].name or eui})

    def _update_table_full_issue(self, full: bool) -> None:
        issue = ISSUE_TABLE_FULL.format(self.entry.entry_id)
        if full:
            ir.async_create_issue(self.hass, DOMAIN, issue, is_fixable=False, severity=ir.IssueSeverity.WARNING,
                                  translation_key="table_full",
                                  translation_placeholders={"max_nodes": self.controller.get("max_nodes", "?")})
        else:
            ir.async_delete_issue(self.hass, DOMAIN, issue)

    def _set_incompatible(self, bad: bool, proto: str = "") -> None:
        issue = ISSUE_INCOMPATIBLE.format(self.entry.entry_id)
        if bad and not self.incompatible:
            _LOGGER.warning("coordinator %s speaks proto %s, this integration proto %s", self.entry.title, proto,
                            PROTO)
            self.incompatible = True
            self._cancel_sync_timer()
            ir.async_create_issue(self.hass, DOMAIN, issue, is_fixable=False, severity=ir.IssueSeverity.ERROR,
                                  translation_key="incompatible_proto",
                                  translation_placeholders={"proto": proto, "supported": str(PROTO)})
            self._notify()
        elif not bad and self.incompatible:
            self.incompatible = False
            ir.async_delete_issue(self.hass, DOMAIN, issue)

    async def async_adopt(self, eui: str, name: str | None = None, flow_id: str | None = None) -> None:
        """Add a display: adopt -> adopted (device), then images on and the stored interval."""
        if name:
            self.store.update_node(eui, name=name)
        if flow_id:
            self._adopting_flow[eui] = flow_id
        try:
            await self.async_call("adopt", eui=eui)
        except BridgeError as err:
            if err.reason == "table_full":
                self.controller["table_full"] = "1"
                self._update_table_full_issue(True)
                self._notify()
            raise
        finally:
            self._adopting_flow.pop(eui, None)
        interval = self.store.node(eui)["interval"] or 0
        await self.async_call("set_node", eui=eui, interval=int(interval), image=1, auto_update=-1)
        self.frames.async_request_refresh(eui, manual=True)  # first content (Text with the name by default)

    async def _enable_taps(self, eui: str) -> None:
        try:
            await self.async_call("set_tap", eui=eui, enable=1, feedback=-1)
        except BridgeError as err:
            _LOGGER.debug("enabling taps of %s failed: %s", eui, err.reason)
            self.store.update_node(eui, tap=None)
            return
        if (node := self.nodes.get(eui)) is not None:
            node["flags"] = str(int(node.get("flags", "0") or 0) | 2)
            self._notify()

    async def async_remove(self, eui: str) -> None:
        """Remove a display from the controller table (removed or unknown_eui = success)."""
        self._removing.add(eui)
        try:
            try:
                await self.async_call("remove", eui=eui)
            except BridgeError as err:
                if err.reason != "unknown_eui":
                    raise
            self.nodes.pop(eui, None)
            self._forget(eui)
            self.store.remove_node(eui)
            ir.async_delete_issue(self.hass, DOMAIN, ISSUE_ORPHAN.format(self.entry.entry_id, eui))
        finally:
            self._removing.discard(eui)
        self._notify()
