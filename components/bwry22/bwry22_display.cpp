// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
#include "bwry22_display.h"

#if defined(USE_ESP32) && defined(USE_DISPLAY)

#include <cstring>

#include "esphome/core/log.h"

namespace esphome::bwry22 {

static const char *const TAG = "bwry22.display";

void Bwry22Display::setup() {
  this->init_internal_(bwry22_image::FRAME_BYTES);  // allocates and calls clear()
  if (this->buffer_ == nullptr)
    this->mark_failed();
}

uint8_t Bwry22Display::map_color(Color color) {
  if (color.r == 255 && color.g == 255 && color.b == 255 && color.w == 255)
    return bwry22_image::PX_BLACK;  // display::COLOR_ON = ink
  return bwry22_image::nearest_colour(color.r, color.g, color.b);
}

void Bwry22Display::clear() { this->fill(Color(255, 255, 255)); }

void Bwry22Display::fill(Color color) {
  if (this->buffer_ == nullptr)
    return;
  if (this->is_clipping()) {
    display::Display::fill(color);
    return;
  }
  bwry22_image::fill(this->buffer_, map_color(color));
}

void HOT Bwry22Display::draw_absolute_pixel_internal(int x, int y, Color color) {
  if (this->buffer_ == nullptr)
    return;
  bwry22_image::set_pixel(this->buffer_, x, y, map_color(color), this->flip_);
}

/// Built-in layout (same as the former per-node example lambda): header bar in the accent colour with the slot
/// name, Line 1 big, Lines 2/3 small, accent stripe at the bottom.
void Bwry22Display::draw_default_layout_(Bwry22Node *t) {
  this->clear();
  const Color black(0, 0, 0), white(255, 255, 255);
  const Color accent = t->accent_color();
  const Color on_accent = strcmp(t->accent_name(), "yellow") == 0 ? black : white;
  this->filled_rectangle(0, 0, this->get_width(), 22, accent);
  if (this->font_header_ != nullptr)
    this->print(4, 11, this->font_header_, on_accent, display::TextAlign::CENTER_LEFT, t->get_name());
  if (this->font_big_ != nullptr)
    this->print(4, 38, this->font_big_, black, display::TextAlign::CENTER_LEFT, t->line(0).c_str());
  display::BaseFont *small = this->font_small_ != nullptr ? this->font_small_ : this->font_big_;
  if (small != nullptr) {
    this->print(4, 63, small, black, display::TextAlign::CENTER_LEFT, t->line(1).c_str());
    this->print(4, 84, small, black, display::TextAlign::CENTER_LEFT, t->line(2).c_str());
  }
  this->filled_rectangle(0, 99, this->get_width(), 5, accent);
}

void Bwry22Display::render_for(Bwry22Node *node) {
  if (this->buffer_ == nullptr || node == nullptr || !node->is_assigned())
    return;
  this->current_ = node;
  if (this->default_layout_) {
    this->draw_default_layout_(node);
  } else {
    this->do_update_();
  }
  this->current_ = nullptr;
  const uint32_t crc = bwry22_image::crc32_ieee(this->buffer_, bwry22_image::FRAME_BYTES);
  ESP_LOGD(TAG, "%s: rendered, crc %08" PRIx32, node->get_name(), crc);
  node->submit_image(this->buffer_, crc);
}

void Bwry22Display::update() {
  if (this->own_node_ != nullptr) {
    this->render_for(this->own_node_);
    return;
  }
  if (this->controller_ == nullptr)
    return;
  for (int i = 0; i < this->controller_->max_nodes(); i++) {
    Bwry22Node *n = this->controller_->node_at(i);
    if (n != nullptr && n->is_assigned())
      this->render_for(n);
  }
}

void Bwry22Display::dump_config() {
  LOG_DISPLAY("", "BWRY 2.2 HA display", this);
  ESP_LOGCONFIG(TAG,
                "  Renders: %s\n"
                "  Layout: %s\n"
                "  Frame: 212x104 landscape -> 104x212 panel, 2 bpp, %d bytes, flip %s",
                this->own_node_ != nullptr ? this->own_node_->get_name() : "every slot (shared)",
                this->default_layout_ ? "built-in" : "lambda/pages", bwry22_image::FRAME_BYTES, YESNO(this->flip_));
  LOG_UPDATE_INTERVAL(this);
}

}  // namespace esphome::bwry22

#endif  // USE_ESP32 && USE_DISPLAY
