// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Streaming PNG -> panel frame decoder of the image pipeline (change ha-image-pipeline): PNG bytes are fed in chunks
// of any length into pngle (the decoder ESPHome's online_image uses, MIT), every pixel goes straight to the 2 bpp
// panel frame (nearest panel colour, transparency on white) - no full-colour image buffer (the dashboard package
// needed 44 KB RGB565). Pictures that are not 212 x 104 are scaled with nearest neighbour while decoding.
// Plain C++ + pngle: tested on the host (tests/test_bwry22_content.py), used by the fetch task in bwry22.cpp.
#pragma once

#if __has_include("esphome/core/defines.h")
#include "esphome/core/defines.h"
#endif
// Inside the ESPHome build this header is compiled (every component header goes into esphome.h) only together with
// the pipeline (content_sources: adds pngle); the host tests include it directly.
#if !defined(USE_ESP32) || defined(USE_BWRY22_CONTENT)
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "bwry22_image.h"
#include "pngle.h"

namespace bwry22_png {

static constexpr uint32_t MAX_SIDE = 4096;  // larger pictures are refused (decoder memory, time)

class FrameDecoder {
 public:
  ~FrameDecoder() { this->end(); }

  /// Start a picture: frame = 5512 B destination (filled white). False when pngle cannot be allocated.
  bool begin(uint8_t *frame, bool flip = false) {
    this->end();
    this->frame_ = frame;
    this->flip_ = flip;
    this->w_ = this->h_ = 0;
    this->error_ = nullptr;
    this->done_ = false;
    this->carry_n_ = 0;
    bwry22_image::fill(frame, bwry22_image::PX_WHITE);
    this->p_ = pngle_new();
    if (this->p_ == nullptr)
      return false;
    pngle_set_user_data(this->p_, this);
    pngle_set_init_callback(this->p_, &FrameDecoder::on_init_);
    pngle_set_draw_callback(this->p_, &FrameDecoder::on_draw_);
    pngle_set_done_callback(this->p_, &FrameDecoder::on_done_);
    return true;
  }

  /// Feed the next chunk (any length, also 1 byte). False on a decoding error (error()). pngle eats only what it can
  /// process; the rest (a few bytes of a chunk header / palette entry) waits in a small carry buffer.
  bool feed(const uint8_t *data, size_t len) {
    if (this->p_ == nullptr || this->error_ != nullptr)
      return false;
    while (len > 0) {
      const uint8_t *src = data;
      size_t n_src = len;
      size_t took = 0;
      if (this->carry_n_ > 0) {
        took = len < CARRY - this->carry_n_ ? len : CARRY - this->carry_n_;
        memcpy(this->carry_ + this->carry_n_, data, took);
        this->carry_n_ += took;
        src = this->carry_;
        n_src = this->carry_n_;
      }
      const int n = pngle_feed(this->p_, src, n_src);
      if (n < 0 || this->error_ != nullptr) {
        if (this->error_ == nullptr)
          this->error_ = pngle_error(this->p_);
        return false;
      }
      if (src == this->carry_) {
        memmove(this->carry_, this->carry_ + n, this->carry_n_ - (size_t) n);
        this->carry_n_ -= (size_t) n;
        data += took;
        len -= took;
        if (n == 0 && this->carry_n_ == CARRY) {
          this->error_ = "PNG chunk header too long";
          return false;
        }
        continue;
      }
      data += n;
      len -= (size_t) n;
      if (len > 0) {  // pngle needs more data for the rest: keep it
        if (len > CARRY) {
          this->error_ = "PNG decoder stalled";
          return false;
        }
        memcpy(this->carry_, data, len);
        this->carry_n_ = len;
        len = 0;
      }
    }
    return true;
  }

  /// The whole picture arrived (IEND).
  bool done() const { return this->done_; }
  const char *error() const { return this->error_; }
  uint32_t width() const { return this->w_; }
  uint32_t height() const { return this->h_; }

  /// Free the decoder (~45 KB while a picture is decoded).
  void end() {
    if (this->p_ != nullptr) {
      pngle_destroy(this->p_);
      this->p_ = nullptr;
    }
  }

 protected:
  static void on_init_(pngle_t *p, uint32_t w, uint32_t h) {
    auto *d = static_cast<FrameDecoder *>(pngle_get_user_data(p));
    if (w == 0 || h == 0 || w > MAX_SIDE || h > MAX_SIDE) {
      d->error_ = "picture too large";
      return;
    }
    d->w_ = w;
    d->h_ = h;
  }

  static void on_draw_(pngle_t *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t rgba[4]) {
    auto *d = static_cast<FrameDecoder *>(pngle_get_user_data(p));
    if (d->error_ != nullptr || d->w_ == 0)
      return;
    // transparency composited on white (logos / stickers), like the HA renderer
    const uint32_t a = rgba[3];
    const uint8_t r = (uint8_t) ((rgba[0] * a + 255u * (255u - a) + 127u) / 255u);
    const uint8_t g = (uint8_t) ((rgba[1] * a + 255u * (255u - a) + 127u) / 255u);
    const uint8_t b = (uint8_t) ((rgba[2] * a + 255u * (255u - a) + 127u) / 255u);
    const uint8_t c = bwry22_image::nearest_colour(r, g, b);
    // nearest neighbour: target pixel t shows source pixel floor(t * src / 212); source block [x, x + w) covers the
    // targets ceil(x * 212 / src) .. ceil((x + w) * 212 / src) - 1 (pngle draws blocks only for interlaced PNGs)
    const uint32_t W = bwry22_image::LAND_W, H = bwry22_image::LAND_H;
    const uint32_t tx0 = (x * W + d->w_ - 1) / d->w_, tx1 = ((x + w) * W + d->w_ - 1) / d->w_;
    const uint32_t ty0 = (y * H + d->h_ - 1) / d->h_, ty1 = ((y + h) * H + d->h_ - 1) / d->h_;
    for (uint32_t ty = ty0; ty < ty1 && ty < H; ty++)
      for (uint32_t tx = tx0; tx < tx1 && tx < W; tx++)
        bwry22_image::set_pixel(d->frame_, (int) tx, (int) ty, c, d->flip_);
  }

  static void on_done_(pngle_t *p) { static_cast<FrameDecoder *>(pngle_get_user_data(p))->done_ = true; }

  static constexpr size_t CARRY = 256;
  pngle_t *p_{nullptr};
  uint8_t carry_[CARRY]{};
  size_t carry_n_{0};
  uint8_t *frame_{nullptr};
  bool flip_{false};
  bool done_{false};
  uint32_t w_{0};
  uint32_t h_{0};
  const char *error_{nullptr};
};

}  // namespace bwry22_png

#endif  // !USE_ESP32 || USE_BWRY22_CONTENT
