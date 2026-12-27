# SPDX-License-Identifier: GPL-3.0-or-later
"""Display content: render (Text / Dashboard / Picture), frame queue and bwry22_put_frame.

Queue per controller: one frame in flight; the newest frame of a display replaces its pending one; manual refreshes
go before periodic ones; `pool_full` -> retry after a buffer is released (`done` or a check-in); a frame whose CRC is
already on the screen (last check-in) or already waiting on the controller is not sent.
"""
from __future__ import annotations

import asyncio
import base64
from dataclasses import dataclass, field
from datetime import timedelta
from io import BytesIO
import logging
import time
from typing import TYPE_CHECKING, Any

from homeassistant.core import CALLBACK_TYPE, callback
from homeassistant.helpers import device_registry as dr
from homeassistant.helpers.event import async_track_time_interval

from .const import CONTENT_SOURCES, DOMAIN, ERR_NOT_CONNECTED
from .content import render_text
from .fetch import ContentError, async_fetch_frame

if TYPE_CHECKING:
    from .bridge import BridgeCoordinator
    from .render import Result

_LOGGER = logging.getLogger(__name__)

SOURCES = CONTENT_SOURCES
RELEASE_WAIT = 600.0  # retry pool_full at the latest after this many seconds


@dataclass
class PendingFrame:
    eui: str
    crc: str
    frame: bytes
    png: bytes
    manual: bool
    queued: float = field(default_factory=time.monotonic)


def _png(result: Result) -> bytes:
    buf = BytesIO()
    result.preview.save(buf, "PNG")
    return buf.getvalue()


class FrameManager:
    """Content and frame sending for all displays of one controller."""

    def __init__(self, coordinator: BridgeCoordinator) -> None:
        self.coordinator = coordinator
        self.hass = coordinator.hass
        self.pending: dict[str, PendingFrame] = {}
        self.in_flight: str | None = None
        self.status: dict[str, str] = {}  # eui -> content status
        self.sent = 0
        self._wake = asyncio.Event()
        self._released = asyncio.Event()
        self._task: asyncio.Task | None = None
        self._timers: dict[str, CALLBACK_TYPE] = {}
        self._unsubs: list[CALLBACK_TYPE] = []
        self._refreshing: dict[str, asyncio.Task] = {}

    # ------------------------------------------------------------ lifecycle
    def start(self) -> None:
        self._unsubs.append(self.coordinator.async_add_event_listener(self._on_event))
        self._unsubs.append(self.coordinator.async_add_listener(self._on_state))
        self._task = self.coordinator.entry.async_create_background_task(self.hass, self._worker(),
                                                                         "bwry22 frame queue")

    async def async_stop(self) -> None:
        for unsub in self._unsubs:
            unsub()
        self._unsubs.clear()
        for unsub in self._timers.values():
            unsub()
        self._timers.clear()
        for task in [*self._refreshing.values(), self._task]:
            if task is not None:
                task.cancel()

    @callback
    def _on_event(self, name: str, eui: str, data: dict[str, str]) -> None:
        if name in ("done", "checkin"):
            self._released.set()

    @callback
    def _on_state(self) -> None:
        if self.coordinator.connected and self.pending:
            self._wake.set()

    # ------------------------------------------------------------ periodic refresh
    @callback
    def async_schedule(self, eui: str) -> None:
        """(Re)arm the periodic refresh of a display from its stored period (minutes, 0 = on demand only)."""
        if unsub := self._timers.pop(eui, None):
            unsub()
        period = int(self.coordinator.store.node(eui)["content"].get("period") or 0)
        if period > 0:

            @callback
            def _periodic(_now: Any) -> None:
                self.async_request_refresh(eui, manual=False)

            self._timers[eui] = async_track_time_interval(self.hass, _periodic, timedelta(minutes=period),
                                                          name=f"bwry22 refresh {eui}")

    @callback
    def async_forget(self, eui: str) -> None:
        if unsub := self._timers.pop(eui, None):
            unsub()
        self.pending.pop(eui, None)
        self.status.pop(eui, None)

    # ------------------------------------------------------------ content
    def _name(self, eui: str) -> str:
        dev = dr.async_get(self.hass).async_get_device_by_identifier((DOMAIN, eui), self.coordinator.entry.entry_id)
        if dev is not None:
            return dev.name_by_user or dev.name or eui
        return self.coordinator.store.node(eui)["name"] or eui

    @callback
    def async_request_refresh(self, eui: str, manual: bool = True) -> asyncio.Task:
        """Render the display's content and queue it (a running render of the same display is replaced)."""
        if (old := self._refreshing.pop(eui, None)) is not None and not old.done():
            old.cancel()
        task = self.coordinator.entry.async_create_background_task(
            self.hass, self.async_refresh(eui, manual), f"bwry22 render {eui}")
        self._refreshing[eui] = task
        return task

    async def async_render(self, eui: str) -> Result:
        content = self.coordinator.store.node(eui)["content"]
        source = content.get("source", "text")
        if source == "text":
            return await self.hass.async_add_executor_job(
                render_text, self._name(eui), content.get("line1", ""), content.get("line2", ""),
                content.get("line3", ""), content.get("accent", "red"))
        dither = "none" if source == "dashboard" else "fs"
        return await async_fetch_frame(self.hass, content.get("url", ""), fit="fill", dither=dither)

    async def async_refresh(self, eui: str, manual: bool = True) -> None:
        self._set_status(eui, "rendering")
        try:
            result = await self.async_render(eui)
        except ContentError as err:
            _LOGGER.warning("content of %s: %s", eui, err)
            self._set_status(eui, err.code)
            return
        png = await self.hass.async_add_executor_job(_png, result)
        self.submit(eui, f"{result.crc:08x}", result.frame, png, manual)

    # ------------------------------------------------------------ queue
    @callback
    def submit(self, eui: str, crc: str, frame: bytes, png: bytes, manual: bool) -> bool:
        """Queue a frame; False when it is skipped (already on the screen or already waiting on the controller)."""
        node = self.coordinator.nodes.get(eui, {})
        on_screen = node.get("crc") == crc
        waiting = self.coordinator.expected_crc.get(eui) == crc and node.get("img") in ("1", "2")
        if (on_screen or waiting) and eui not in self.pending:
            self._set_status(eui, "unchanged" if on_screen else "sent")
            return False
        old = self.pending.get(eui)
        self.pending[eui] = PendingFrame(eui, crc, frame, png, manual or bool(old and old.manual))
        self._set_status(eui, "queued")
        self._wake.set()
        return True

    def _next(self) -> PendingFrame | None:
        if not self.pending:
            return None
        return min(self.pending.values(), key=lambda p: (not p.manual, p.queued))

    async def _worker(self) -> None:
        while True:
            await self._wake.wait()
            self._wake.clear()
            while self.coordinator.connected and (item := self._next()) is not None:
                del self.pending[item.eui]
                self.in_flight = item.eui
                try:
                    retry = await self._send(item)
                finally:
                    self.in_flight = None
                if retry:
                    if item.eui not in self.pending:  # a newer frame of this display wins
                        self.pending[item.eui] = item
                    self._released.clear()
                    try:
                        async with asyncio.timeout(RELEASE_WAIT):
                            await self._released.wait()
                    except TimeoutError:
                        pass

    async def _send(self, item: PendingFrame) -> bool:
        """Send one frame; True = retry later (pool full / not connected)."""
        from .bridge import BridgeError  # noqa: PLC0415 - circular import

        self._set_status(item.eui, "sending")
        try:
            await self.coordinator.async_call("put_frame", eui=item.eui, crc=item.crc, offset=0,
                                              data=base64.b64encode(item.frame).decode())
        except BridgeError as err:
            if err.reason == "pool_full":
                self._set_status(item.eui, "pool_full")
                return True
            if err.reason == ERR_NOT_CONNECTED:
                self._set_status(item.eui, "queued")
                return True
            self._set_status(item.eui, err.reason)
            return False
        self.sent += 1
        self.coordinator.expected_crc[item.eui] = item.crc
        self.coordinator.store.set_frame(item.eui, item.crc, item.frame, item.png)
        self._set_status(item.eui, "sent")
        return False

    @callback
    def _set_status(self, eui: str, status: str) -> None:
        if self.status.get(eui) != status:
            self.status[eui] = status
            self.coordinator.async_notify()

    def diagnostics(self) -> dict[str, Any]:
        return {"pending": sorted(self.pending), "in_flight": self.in_flight, "status": dict(self.status),
                "sent": self.sent}
