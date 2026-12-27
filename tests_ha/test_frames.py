# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 5.4: frame queue and bwry22_put_frame (frame arrived, unchanged image, pool full, priority)."""
from __future__ import annotations

import base64
from datetime import timedelta
import zlib

import pytest
from homeassistant.const import STATE_ON
from homeassistant.core import HomeAssistant
from homeassistant.helpers import entity_registry as er
from pytest_homeassistant_custom_component.common import async_fire_time_changed

from custom_components.bwry22.content import render_text
from custom_components.bwry22.frames import PendingFrame

EUI = "28dba7fffefc9366"
EUI2 = "0000000000000002"


def _puts(fake) -> list[dict]:
    return [d for a, d in fake.calls if a == "put_frame"]


@pytest.fixture
async def setup(hass: HomeAssistant, make_controller, add_entry):
    ctrl = make_controller(buffers=1)
    for e in (EUI, EUI2):
        ctrl.fake.handle("adopt", {"eui": e})
    entry = await add_entry(ctrl)
    return ctrl, entry


async def test_frame_reaches_screen(hass: HomeAssistant, setup) -> None:
    ctrl, entry = setup
    coord = entry.runtime_data
    coord.store.update_node(EUI, content={"line1": "Zażółć", "line2": "gęślą", "accent": "yellow"})
    await coord.frames.async_refresh(EUI)
    await hass.async_block_till_done()
    puts = _puts(ctrl.fake)
    assert len(puts) == 1
    frame = base64.b64decode(puts[0]["data"])
    crc = puts[0]["crc"]
    assert len(frame) == 5512 and f"{zlib.crc32(frame) & 0xFFFFFFFF:08x}" == crc
    assert coord.frames.status[EUI] == "sent" and coord.expected_crc[EUI] == crc
    assert coord.store.frame(EUI)[0] == crc
    ctrl.fake.checkin(EUI, crc=crc, img=3)
    await hass.async_block_till_done()
    eid = er.async_get(hass).async_get_entity_id("binary_sensor", "bwry22", f"{EUI}_screen_current")
    assert hass.states.get(eid).state == STATE_ON


async def test_unchanged_image_is_not_sent(hass: HomeAssistant, setup, freezer) -> None:
    ctrl, entry = setup
    coord = entry.runtime_data
    coord.store.update_node(EUI, content={"line1": "Stały tekst", "period": 1})
    name = coord.node_devices()[EUI].name
    crc = f"{render_text(name, 'Stały tekst', '', '', 'red').crc:08x}"
    ctrl.fake.checkin(EUI, crc=crc, img=3)
    coord.frames.async_schedule(EUI)
    await hass.async_block_till_done()
    freezer.tick(timedelta(minutes=1, seconds=1))
    async_fire_time_changed(hass)
    await hass.async_block_till_done()
    await coord.frames._refreshing[EUI]
    await hass.async_block_till_done()
    assert _puts(ctrl.fake) == []
    assert coord.frames.status[EUI] == "unchanged"
    coord.store.update_node(EUI, content={"line1": "Nowy tekst"})
    freezer.tick(timedelta(minutes=1, seconds=1))
    async_fire_time_changed(hass)
    await hass.async_block_till_done()
    await coord.frames._refreshing[EUI]
    await hass.async_block_till_done()
    assert len(_puts(ctrl.fake)) == 1


async def test_pool_full_retries_newest(hass: HomeAssistant, setup) -> None:
    ctrl, entry = setup
    coord = entry.runtime_data
    await coord.frames.async_refresh(EUI)
    await hass.async_block_till_done()
    assert ctrl.fake.buffers_used == 1  # EUI holds the only buffer
    coord.store.update_node(EUI2, content={"line1": "pierwsza"})
    await coord.frames.async_refresh(EUI2)
    await hass.async_block_till_done()
    assert coord.frames.status[EUI2] == "pool_full"
    assert EUI2 in coord.frames.pending
    coord.store.update_node(EUI2, content={"line1": "druga"})  # newer content while waiting
    await coord.frames.async_refresh(EUI2)
    await hass.async_block_till_done()
    newest = coord.frames.pending[EUI2].crc
    n = len(_puts(ctrl.fake))
    ctrl.fake.buffers_used = 0  # EUI drew its frame: the buffer is free
    ctrl.fake.event("done", EUI, crc=coord.expected_crc[EUI], result=0)
    await hass.async_block_till_done()
    puts = _puts(ctrl.fake)[n:]
    assert [p["crc"] for p in puts] == [newest]
    assert coord.frames.status[EUI2] == "sent" and coord.frames.pending == {}


async def test_manual_before_periodic(hass: HomeAssistant, setup) -> None:
    _, entry = setup
    fm = entry.runtime_data.frames
    fm.pending = {EUI: PendingFrame(EUI, "1", b"", b"", manual=False, queued=1.0),
                  EUI2: PendingFrame(EUI2, "2", b"", b"", manual=True, queued=2.0)}
    assert fm._next().eui == EUI2
    fm.pending = {}


async def test_bad_url_sets_status_without_request(hass: HomeAssistant, setup, aioclient_mock) -> None:
    ctrl, entry = setup
    coord = entry.runtime_data
    coord.store.update_node(EUI, content={"source": "dashboard", "url": "puppet:10000/x"})
    await coord.frames.async_refresh(EUI)
    assert coord.frames.status[EUI] == "bad_url"
    assert aioclient_mock.call_count == 0 and _puts(ctrl.fake) == []


async def test_empty_url_sets_no_url_status(hass: HomeAssistant, setup, aioclient_mock) -> None:
    """public-release-sales 1.3: an image source without an address says so (not "invalid URL")."""
    ctrl, entry = setup
    coord = entry.runtime_data
    coord.store.update_node(EUI, content={"source": "dashboard", "url": "  "})
    await coord.frames.async_refresh(EUI)
    assert coord.frames.status[EUI] == "no_url"
    assert aioclient_mock.call_count == 0 and _puts(ctrl.fake) == []
    eid = er.async_get(hass).async_get_entity_id("sensor", "bwry22", f"{EUI}_content_status")
    await hass.async_block_till_done()
    assert hass.states.get(eid).state == "no_url"
