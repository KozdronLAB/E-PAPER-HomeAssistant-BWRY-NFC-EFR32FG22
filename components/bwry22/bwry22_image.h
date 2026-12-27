// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// 2 bpp frame packing for the BWRY 2.2 HA node (EL021TS1, 104 x 212 panel memory).
// Pure C++ with no ESPHome dependencies so it can be compiled on the host and
// checked byte-for-byte against tools/make_image.py (see tests/test_bwry22_image.py).
//
// Layout (identical to make_image.py to_panel()):
//   - landscape canvas 212 x 104 (x = lx 0..211, y = ly 0..103)
//   - panel row    = lx            (flip: 211 - lx)   -> 212 rows
//   - panel column = 103 - ly                          -> 104 px per row, 26 bytes
//   - 4 px per byte, first pixel in the top bits (bits 7..6)
//   - colours: 00 black, 01 white, 10 yellow, 11 red
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace bwry22_image {

static constexpr int LAND_W = 212;   // landscape width  (= panel rows)
static constexpr int LAND_H = 104;   // landscape height (= panel row length)
static constexpr int ROW_BYTES = LAND_H / 4;              // 26
static constexpr int FRAME_BYTES = LAND_W * ROW_BYTES;    // 5512

enum PixelColour : uint8_t { PX_BLACK = 0, PX_WHITE = 1, PX_YELLOW = 2, PX_RED = 3 };

// Palette RGB values exactly as make_image.py PAL (dict order = tie-break order).
struct PaletteEntry {
  uint8_t r, g, b, code;
};
static constexpr PaletteEntry PALETTE[4] = {
    {0, 0, 0, PX_BLACK},
    {255, 255, 255, PX_WHITE},
    {255, 200, 0, PX_YELLOW},
    {200, 0, 0, PX_RED},
};

/// Nearest palette colour by squared RGB distance (first match wins on ties, like Python min()).
inline uint8_t nearest_colour(uint8_t r, uint8_t g, uint8_t b) {
  uint8_t best = PALETTE[0].code;
  int32_t best_d = INT32_MAX;
  for (const auto &p : PALETTE) {
    int32_t dr = int32_t(p.r) - r, dg = int32_t(p.g) - g, db = int32_t(p.b) - b;
    int32_t d = dr * dr + dg * dg + db * db;
    if (d < best_d) {
      best_d = d;
      best = p.code;
    }
  }
  return best;
}

/// Write one landscape pixel into the panel frame. Out-of-range pixels are ignored.
inline void set_pixel(uint8_t *frame, int lx, int ly, uint8_t colour, bool flip) {
  if (lx < 0 || ly < 0 || lx >= LAND_W || ly >= LAND_H)
    return;
  const int row = flip ? (LAND_W - 1 - lx) : lx;
  const int col = LAND_H - 1 - ly;
  uint8_t *p = frame + row * ROW_BYTES + (col >> 2);
  const int shift = 6 - 2 * (col & 3);
  *p = uint8_t((*p & ~(0x3 << shift)) | ((colour & 0x3) << shift));
}

/// Read one landscape pixel back (used by tests).
inline uint8_t get_pixel(const uint8_t *frame, int lx, int ly, bool flip) {
  const int row = flip ? (LAND_W - 1 - lx) : lx;
  const int col = LAND_H - 1 - ly;
  const int shift = 6 - 2 * (col & 3);
  return (frame[row * ROW_BYTES + (col >> 2)] >> shift) & 0x3;
}

inline void fill(uint8_t *frame, uint8_t colour) {
  const uint8_t c = colour & 0x3;
  memset(frame, c | (c << 2) | (c << 4) | (c << 6), FRAME_BYTES);
}

/// CRC-32 (IEEE 802.3, reflected poly 0xEDB88320, init/xorout 0xFFFFFFFF) = zlib.crc32().
inline uint32_t crc32_ieee(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int k = 0; k < 8; k++)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

}  // namespace bwry22_image
