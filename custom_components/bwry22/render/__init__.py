# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 KozdronLAB
"""BWRY 2.2 HA renderer: any picture -> 212 x 104 frame in the 4 panel colours (2 bpp, 5512 B) + preview PNG.

Pure Python + Pillow, no Home Assistant dependency. The palette, nearest-colour rule (first entry wins on a tie), frame
layout and CRC are identical to components/bwry22/bwry22_image.h and tools/make_image.py (tests/test_bwry22_render.py
compares them byte for byte with the C++ code the controller runs).

    from bwry22_render import convert
    res = convert(Image.open("photo.jpg"), fit="fill", rotate=0, dither="fs")
    res.preview.save("photo.png")      # 212 x 104, only the 4 panel colours (what the controller downloads)
    res.frame, res.crc                 # 5512 B panel frame, CRC-32 (= the CRC the display reports after a check-in)
"""
from __future__ import annotations

import zlib
from dataclasses import dataclass

from PIL import Image, ImageOps

W, H = 212, 104                    # landscape canvas (panel: 212 rows of 104 px)
ROW_BYTES = H // 4                 # 26
FRAME_BYTES = W * ROW_BYTES        # 5512
BLACK, WHITE, YELLOW, RED = (0, 0, 0), (255, 255, 255), (255, 200, 0), (200, 0, 0)
PALETTE = (BLACK, WHITE, YELLOW, RED)   # index = 2-bit panel code (00 black, 01 white, 10 yellow, 11 red)
COLOUR_NAMES = ("czarny", "biały", "żółty", "czerwony")
FITS = ("fill", "fit")             # fill: cover + centre crop; fit: whole picture, white margins
DITHERS = ("none", "fs")           # fs = Floyd-Steinberg
ROTATIONS = (0, 90, 180, 270)      # clockwise, applied before fitting


def pixels(im: Image.Image):
    """Flat pixel sequence (Pillow >= 12.1: get_flattened_data; older Pillow in HA: getdata)."""
    f = getattr(im, "get_flattened_data", None)
    return list(f() if f is not None else im.getdata())


def nearest_colour(r: int, g: int, b: int) -> int:
    """Index of the nearest palette colour (squared RGB distance; the first one wins on a tie, like the C++)."""
    best, best_d = 0, None
    for i, (pr, pg, pb) in enumerate(PALETTE):
        d = (pr - r) ** 2 + (pg - g) ** 2 + (pb - b) ** 2
        if best_d is None or d < best_d:
            best, best_d = i, d
    return best


def pack_frame(codes, flip: bool = False) -> bytes:
    """codes[y][x] (landscape, 0..3) -> 5512 B panel frame (row = x, column = 103 - y, 4 px per byte, MSB first)."""
    buf = bytearray(FRAME_BYTES)
    for row in range(W):
        lx = (W - 1 - row) if flip else row
        base = row * ROW_BYTES
        for col in range(0, H, 4):
            b = 0
            for k in range(4):
                b = (b << 2) | codes[H - 1 - (col + k)][lx]
            buf[base + col // 4] = b
    return bytes(buf)


def unpack_frame(frame: bytes, flip: bool = False):
    """5512 B panel frame -> codes[y][x] (inverse of pack_frame)."""
    if len(frame) != FRAME_BYTES:
        raise ValueError(f"frame must have {FRAME_BYTES} bytes, got {len(frame)}")
    codes = [[0] * W for _ in range(H)]
    for row in range(W):
        lx = (W - 1 - row) if flip else row
        for col in range(H):
            shift = 6 - 2 * (col & 3)
            codes[H - 1 - col][lx] = (frame[row * ROW_BYTES + (col >> 2)] >> shift) & 3
    return codes


def crc32(frame: bytes) -> int:
    return zlib.crc32(frame) & 0xFFFFFFFF


def _flatten(im: Image.Image) -> Image.Image:
    """Any mode -> RGB; transparency composited on white (stickers, logos)."""
    if im.mode in ("RGBA", "LA") or (im.mode == "P" and "transparency" in im.info):
        im = im.convert("RGBA")
        bg = Image.new("RGBA", im.size, WHITE + (255,))
        bg.alpha_composite(im)
        return bg.convert("RGB")
    return im.convert("RGB")


def _rotate(im: Image.Image, rotate: int) -> Image.Image:
    if rotate not in ROTATIONS:
        raise ValueError(f"rotate must be one of {ROTATIONS}")
    return {0: im, 90: im.transpose(Image.Transpose.ROTATE_270), 180: im.transpose(Image.Transpose.ROTATE_180),
            270: im.transpose(Image.Transpose.ROTATE_90)}[rotate]


def _fit(im: Image.Image, fit: str) -> Image.Image:
    if fit not in FITS:
        raise ValueError(f"fit must be one of {FITS}")
    if im.size == (W, H):
        return im  # already panel sized: no resampling (a preview converts to itself)
    w, h = im.size
    if fit == "fill":
        s = max(W / w, H / h)
        nw, nh = max(W, round(w * s)), max(H, round(h * s))
        im = im.resize((nw, nh), Image.Resampling.LANCZOS)
        x0, y0 = (nw - W) // 2, (nh - H) // 2
        return im.crop((x0, y0, x0 + W, y0 + H))
    s = min(W / w, H / h)
    nw, nh = max(1, min(W, round(w * s))), max(1, min(H, round(h * s)))
    canvas = Image.new("RGB", (W, H), WHITE)
    canvas.paste(im.resize((nw, nh), Image.Resampling.LANCZOS), ((W - nw) // 2, (H - nh) // 2))
    return canvas


def quantize(im: Image.Image, dither: str = "none"):
    """212 x 104 RGB -> codes[y][x] in 0..3. dither: none (nearest colour) or fs (Floyd-Steinberg, integer maths ->
    deterministic). Pixels already in the palette keep their colour (zero error), so quantize is idempotent."""
    if dither not in DITHERS:
        raise ValueError(f"dither must be one of {DITHERS}")
    px = pixels(im.convert("RGB"))
    codes = [[0] * W for _ in range(H)]
    if dither == "none":
        for y in range(H):
            row = codes[y]
            for x in range(W):
                row[x] = nearest_colour(*px[y * W + x])
        return codes
    # Floyd-Steinberg in 1/16 units: buf holds value * 16 per channel
    buf = [[c * 16 for c in p] for p in px]
    for y in range(H):
        for x in range(W):
            v = buf[y * W + x]
            r, g, b = (min(255, max(0, (c + 8) >> 4)) for c in v)
            i = nearest_colour(r, g, b)
            codes[y][x] = i
            pr = PALETTE[i]
            err = [v[k] - pr[k] * 16 for k in range(3)]
            for dx, dy, wgt in ((1, 0, 7), (-1, 1, 3), (0, 1, 5), (1, 1, 1)):
                nx, ny = x + dx, y + dy
                if 0 <= nx < W and ny < H:
                    t = buf[ny * W + nx]
                    for k in range(3):
                        t[k] += (err[k] * wgt) // 16
    return codes


def codes_to_image(codes) -> Image.Image:
    """codes[y][x] -> 212 x 104 palette PNG image (mode P, exactly the 4 panel colours)."""
    im = Image.new("P", (W, H))
    flat = []
    for c in PALETTE:
        flat.extend(c)
    im.putpalette(flat + [0] * (768 - len(flat)))
    im.putdata([c for row in codes for c in row])
    return im


@dataclass
class Result:
    preview: Image.Image   # 212 x 104, mode P, 4 panel colours
    frame: bytes           # 5512 B panel frame (flip = False, as the controller draws it)
    crc: int               # CRC-32 of the frame

    def shares(self):
        return colour_shares(self.preview)


def convert(im: Image.Image, fit: str = "fill", rotate: int = 0, dither: str = "none", flip: bool = False) -> Result:
    """Picture -> panel frame + preview. EXIF orientation of phone photos is applied first, then rotate (clockwise),
    fit (fill / fit) to 212 x 104, then quantisation to the 4 panel colours (dither none / fs)."""
    im = ImageOps.exif_transpose(im)
    im = _fit(_rotate(_flatten(im), int(rotate)), fit)
    codes = quantize(im, dither)
    frame = pack_frame(codes, flip)
    return Result(codes_to_image(codes), frame, crc32(frame))


def colour_shares(im: Image.Image):
    """Share of each panel colour in % (nearest colour per pixel) -> {name: percent}."""
    rgb = im.convert("RGB")
    counts = [0, 0, 0, 0]
    for p in pixels(rgb):
        counts[nearest_colour(*p)] += 1
    n = rgb.size[0] * rgb.size[1]
    return {COLOUR_NAMES[i]: 100.0 * counts[i] / n for i in range(4)}
