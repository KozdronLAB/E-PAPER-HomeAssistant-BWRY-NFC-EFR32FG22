# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 5.3: Dashboard/Picture download - URL validation, 15 s / 2 MB limits, no blocking of the HA loop."""
from __future__ import annotations

import asyncio
from io import BytesIO
import time

from PIL import Image
import pytest
from homeassistant.core import HomeAssistant
from pytest_homeassistant_custom_component.test_util.aiohttp import AiohttpClientMockResponse

from custom_components.bwry22 import fetch
from custom_components.bwry22.fetch import ContentError, async_fetch_frame

URL = "http://puppet.local:10000/dashboard-epaper/0?viewport=212x104&format=png"


def _png(size=(212, 104), colour=(255, 0, 0)) -> bytes:
    buf = BytesIO()
    Image.new("RGB", size, colour).save(buf, "PNG")
    return buf.getvalue()


@pytest.mark.parametrize("url", ["puppet.local:10000/x", "ftp://host/x.png", "file:///etc/passwd"])
async def test_bad_url_makes_no_request(hass: HomeAssistant, aioclient_mock, url: str) -> None:
    with pytest.raises(ContentError) as err:
        await async_fetch_frame(hass, url)
    assert err.value.code == "bad_url"


@pytest.mark.parametrize("url", ["", "   "])
async def test_empty_url_is_no_url(hass: HomeAssistant, aioclient_mock, url: str) -> None:
    with pytest.raises(ContentError) as err:
        await async_fetch_frame(hass, url)
    assert err.value.code == "no_url" and aioclient_mock.call_count == 0
    assert aioclient_mock.call_count == 0


async def test_png_to_frame(hass: HomeAssistant, aioclient_mock) -> None:
    aioclient_mock.get(URL, content=_png(colour=(255, 0, 0)))
    res = await async_fetch_frame(hass, URL)
    assert len(res.frame) == 5512 and res.frame == bytes([0xFF]) * 5512  # all red (code 3)


async def test_slow_server_does_not_block(hass: HomeAssistant, aioclient_mock) -> None:
    async def slow(method, url, data):
        await asyncio.sleep(12)
        return AiohttpClientMockResponse(method, url, response=_png((424, 208)))

    aioclient_mock.get(URL, side_effect=slow)
    ticks = 0

    async def ticker() -> None:
        nonlocal ticks
        while True:
            await asyncio.sleep(0.1)
            ticks += 1

    task = asyncio.create_task(ticker())
    t0 = time.monotonic()
    try:
        res = await async_fetch_frame(hass, URL)
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
    took = time.monotonic() - t0
    assert len(res.frame) == 5512
    assert 12 <= took < 15
    assert ticks >= 100  # the loop kept running the whole time


async def test_timeout(hass: HomeAssistant, aioclient_mock, monkeypatch) -> None:
    monkeypatch.setattr(fetch, "FETCH_TIMEOUT", 0.2)

    async def hang(method, url, data):
        await asyncio.sleep(5)

    aioclient_mock.get(URL, side_effect=hang)
    with pytest.raises(ContentError) as err:
        await async_fetch_frame(hass, URL)
    assert err.value.code == "timeout"


async def test_too_large(hass: HomeAssistant, aioclient_mock) -> None:
    aioclient_mock.get(URL, content=b"\0" * (fetch.FETCH_MAX_BYTES + 1))
    with pytest.raises(ContentError) as err:
        await async_fetch_frame(hass, URL)
    assert err.value.code == "too_large"


async def test_http_error_and_bad_image(hass: HomeAssistant, aioclient_mock) -> None:
    aioclient_mock.get(URL, status=502)
    with pytest.raises(ContentError) as err:
        await async_fetch_frame(hass, URL)
    assert err.value.code == "http_error" and err.value.detail == "502"
    aioclient_mock.clear_requests()
    aioclient_mock.get(URL, content=b"<html>login</html>")
    with pytest.raises(ContentError) as err:
        await async_fetch_frame(hass, URL)
    assert err.value.code == "bad_image"
