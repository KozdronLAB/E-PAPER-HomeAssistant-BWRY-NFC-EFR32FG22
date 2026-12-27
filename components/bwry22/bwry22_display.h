// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// ESPHome display platform `bwry22`: renders a node's 212 x 104 landscape image (black / white / red / yellow)
// with the standard display API into the 2 bpp panel frame of the BWRY 2.2 HA node (layout identical to
// tools/make_image.py, see bwry22_image.h) and hands it to the node for transfer.
//
// Two modes:
//  * shared (no node_id): one display renders every slot of the controller in turn, one frame buffer for all;
//    inside a lambda `id(<display id>).node()` is the slot being drawn. Without lambda/pages the built-in
//    layout (header bar with the slot name, Line 1..3, accent stripe) is drawn with header/big/small fonts.
//  * per node (node_id: <slot id>): the old behaviour, this display renders only that slot.
#pragma once

#include "esphome/core/defines.h"
#ifdef USE_DISPLAY

#include "esphome/core/component.h"
#include "esphome/components/display/display_buffer.h"
#include "bwry22.h"

namespace esphome::bwry22 {

class Bwry22Display : public display::DisplayBuffer, public NodeRenderer {
 public:
  void set_node(Bwry22Node *node) { this->own_node_ = node; }
  void set_controller(Bwry22Controller *c) { this->controller_ = c; }
  void set_flip(bool flip) { this->flip_ = flip; }
  void set_default_layout(bool v) { this->default_layout_ = v; }
  void set_fonts(display::BaseFont *header, display::BaseFont *big, display::BaseFont *small) {
    this->font_header_ = header;
    this->font_big_ = big;
    this->font_small_ = small;
  }

  /// The slot being drawn (for lambdas); outside a render the display's own node (per-node mode) or nullptr.
  Bwry22Node *node() const { return this->current_ != nullptr ? this->current_ : this->own_node_; }

  void setup() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::PROCESSOR; }

  void render_for(Bwry22Node *node) override;

  /// Fill with white (paper), not COLOR_OFF/black like the generic Display::clear().
  void clear() override;
  void fill(Color color) override;
  display::DisplayType get_display_type() override { return display::DisplayType::DISPLAY_TYPE_COLOR; }

  /// Map an ESPHome colour onto the 4 panel colours. COLOR_ON (the default "ink" of drawing calls without
  /// an explicit colour) maps to black; everything else to the nearest palette colour.
  static uint8_t map_color(Color color);

 protected:
  void draw_absolute_pixel_internal(int x, int y, Color color) override;
  int get_width_internal() override { return bwry22_image::LAND_W; }
  int get_height_internal() override { return bwry22_image::LAND_H; }
  void draw_default_layout_(Bwry22Node *t);

  Bwry22Node *own_node_{nullptr};
  Bwry22Node *current_{nullptr};
  Bwry22Controller *controller_{nullptr};
  display::BaseFont *font_header_{nullptr};
  display::BaseFont *font_big_{nullptr};
  display::BaseFont *font_small_{nullptr};
  bool default_layout_{false};
  bool flip_{false};
};

}  // namespace esphome::bwry22

#endif  // USE_DISPLAY
