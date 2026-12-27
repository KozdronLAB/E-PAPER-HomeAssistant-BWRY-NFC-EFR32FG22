# SPDX-License-Identifier: GPL-3.0-or-later
"""Dashboard/Picture source: download a PNG/JPEG from a user URL (e.g. Puppet) and convert it to a panel frame.

Non-blocking: aiohttp from the HA session with a 15 s total limit and a 2 MB size limit; decoding and quantisation
run in an executor. Every failure is a ContentError whose `code` becomes the content status.
"""
from __future__ import annotations

import asyncio
from io import BytesIO

import aiohttp
from PIL import Image, UnidentifiedImageError

from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .render import Result, convert

FETCH_TIMEOUT = 15.0
FETCH_MAX_BYTES = 2 * 1024 * 1024


class ContentError(Exception):
    """Content could not be produced; `code` is the content status (bad_url, timeout, too_large, ...)."""

    def __init__(self, code: str, detail: str = "") -> None:
        super().__init__(f"{code}: {detail}" if detail else code)
        self.code = code
        self.detail = detail


def valid_url(url: str) -> bool:
    return isinstance(url, str) and url.strip().lower().startswith(("http://", "https://")) and len(url) > 8


async def async_fetch(hass: HomeAssistant, url: str) -> bytes:
    """Download at most FETCH_MAX_BYTES within FETCH_TIMEOUT seconds."""
    if not isinstance(url, str) or not url.strip():
        raise ContentError("no_url", "")
    if not valid_url(url):
        raise ContentError("bad_url", url)
    session = async_get_clientsession(hass)
    try:
        async with asyncio.timeout(FETCH_TIMEOUT), session.get(url.strip()) as resp:
            if resp.status != 200:
                raise ContentError("http_error", str(resp.status))
            length = resp.headers.get("Content-Length")
            if length and length.isdigit() and int(length) > FETCH_MAX_BYTES:
                raise ContentError("too_large", length)
            data = bytearray()
            async for chunk in resp.content.iter_chunked(65536):
                data.extend(chunk)
                if len(data) > FETCH_MAX_BYTES:
                    raise ContentError("too_large", str(len(data)))
            return bytes(data)
    except TimeoutError as err:
        raise ContentError("timeout", url) from err
    except aiohttp.ClientError as err:
        raise ContentError("network", str(err)) from err


def decode_and_convert(data: bytes, fit: str = "fill", dither: str = "fs") -> Result:
    """PNG/JPEG bytes -> panel frame (blocking: run in an executor)."""
    try:
        with Image.open(BytesIO(data)) as im:
            im.load()
            return convert(im, fit=fit, dither=dither)
    except (UnidentifiedImageError, OSError, ValueError) as err:
        raise ContentError("bad_image", str(err)) from err


async def async_fetch_frame(hass: HomeAssistant, url: str, fit: str = "fill", dither: str = "fs") -> Result:
    data = await async_fetch(hass, url)
    return await hass.async_add_executor_job(decode_and_convert, data, fit, dither)
