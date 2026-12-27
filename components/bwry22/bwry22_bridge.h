// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// ESPHome side of the bridge front (bwry22: mode: bridge) and of the slot export action (slot mode, slot_export:
// true). The logic lives in bwry22_bridge_proto.h (host-tested); this file connects it to the radio core
// (Bwry22Controller), the native API (actions + events, contract docs/deweloper/kontrakt-mostu.md) and the
// controller entities of bridge mode (design decision 7: a fixed list, independent of max_nodes).
#pragma once

#include "bwry22.h"

#if defined(USE_BWRY22_BRIDGE) || defined(USE_BWRY22_SLOT_EXPORT)

#include "esphome/components/api/custom_api_device.h"
#include "bwry22_api.h"
#include "bwry22_bridge_proto.h"

namespace esphome::bwry22 {

#ifdef USE_BWRY22_BRIDGE
class Bwry22Bridge;

class BridgePairingSwitch : public switch_::Switch {
 public:
  void set_bridge(Bwry22Bridge *b) { this->bridge_ = b; }

 protected:
  void write_state(bool state) override;
  Bwry22Bridge *bridge_{nullptr};
};

class Bwry22Bridge : public Component,
                     public api::CustomAPIDevice,
                     public bwry22_bridge::RadioPort,
                     public bwry22_bridge::Store {
 public:
  void set_controller(Bwry22Controller *c) { this->controller_ = c; }
  void set_max_nodes(int n) { this->max_nodes_ = n; }
  void set_image_buffers(int k) { this->k_ = k; }
  void set_event_queue(int n) { this->logic_.events.set_capacity((size_t) n); }
  void set_pairing_timeout(uint32_t ms) { this->logic_.set_pairing_timeout_ms(ms); }
  void set_nfc_state_format(uint8_t f) { this->logic_.set_nfc_state_format(f); }
  void set_bench_sim(int n, uint16_t interval_s, uint16_t tap_permille) {
    this->sim_n_ = n;
    this->sim_interval_ = interval_s;
    this->sim_taps_ = tap_permille;
  }
  void set_pairing_switch(BridgePairingSwitch *s) { this->pairing_switch_ = s; }
  void set_nodes_sensor(sensor::Sensor *s) { this->nodes_sensor_ = s; }
  void set_discovered_sensor(sensor::Sensor *s) { this->discovered_sensor_ = s; }
  void set_buffers_sensor(sensor::Sensor *s) { this->buffers_sensor_ = s; }
  void set_heap_free_sensor(sensor::Sensor *s) { this->heap_free_sensor_ = s; }
  void set_heap_block_sensor(sensor::Sensor *s) { this->heap_block_sensor_ = s; }
  void set_dropped_sensor(sensor::Sensor *s) { this->dropped_sensor_ = s; }
  void set_generation_sensor(sensor::Sensor *s) { this->generation_sensor_ = s; }
  void set_table_full_binary_sensor(binary_sensor::BinarySensor *s) { this->table_full_sensor_ = s; }
  void set_release_text_sensor(text_sensor::TextSensor *s) { this->release_sensor_ = s; }

  // Before the controller (AFTER_WIFI): the table is assigned to the radio core when the controller restores the
  // check-in predictions.
  float get_setup_priority() const override { return setup_priority::DATA; }
  void setup() override;
  void loop() override;
  void dump_config() override;

  // ---- radio core -> bridge front (Bwry22Controller::front_*)
  bool used(int idx) const { return this->logic_.table.used(idx); }
  const uint8_t *eui(int idx) const { return this->logic_.table.at(idx).eui; }
  void on_radio_event(const RadioEvent &e) { this->logic_.on_radio(e, millis()); }
  void on_unknown_checkin(const RadioEvent &e) { this->logic_.on_unknown_checkin(e, millis()); }
  bool tap_wanted(int idx) const { return this->logic_.tap_listen_wanted(idx); }
  void on_pairing(bool on);

  // ---- API actions (contract proto 1)
  void on_adopt(std::string eui);
  void on_remove(std::string eui);
  void on_set_node(std::string eui, int32_t interval, int32_t image, int32_t auto_update);
  void on_led(std::string eui, int32_t mask, int32_t ms);
  void on_set_nfc(std::string eui, int32_t mode, std::string url, std::string state, int32_t min_interval);
  void on_set_tap(std::string eui, int32_t enable, int32_t feedback);
  void on_put_frame(std::string eui, std::string crc, int32_t offset, std::string data);
  void on_fw_install(std::string eui, int32_t force);
  void on_pairing_action(int32_t enable);
  void on_sync(int32_t nonce);

  // ---- bwry22_bridge::RadioPort
  void assign(int idx, const uint8_t *eui, bool image_enabled) override;
  void release(int idx) override;
  void set_interval(int idx, uint16_t s) override { this->controller_->set_interval(idx, s); }
  void set_hint(int idx, uint16_t s) override { this->controller_->set_interval_hint(idx, s); }
  void queue_led(int idx, uint8_t mask, uint16_t ms) override { this->controller_->queue_led(idx, mask, ms); }
  void publish_image(int idx, const uint8_t *buf, uint32_t crc, uint16_t len) override {
    this->controller_->publish_image(idx, buf, crc, len);
  }
  void set_image_enabled(int idx, bool en) override { this->controller_->set_image_enabled(idx, en); }
  void publish_nfc(int idx, uint8_t *buf, const uint8_t *img, uint32_t crc) override {
    this->controller_->publish_nfc(idx, buf, img, crc);
  }
  void set_tap_config(int idx, uint8_t cfg, bool feedback) override {
    this->controller_->set_tap_config(idx, cfg, feedback);
  }
  void set_fw_wanted(int idx, bool on) override { this->controller_->set_fw_wanted(idx, on); }
  bool has_fw() const override { return this->controller_->has_node_firmware(); }
  uint16_t fw_version() const override { return this->controller_->node_firmware_version(); }
  bool heap_ok() const override;

  // ---- bwry22_bridge::Store (NVS preferences)
  bool load_header(bwry22_bridge::Header *h) override;
  bool save_header(const bwry22_bridge::Header &h) override;
  bool load_chunk(int i, bwry22_bridge::Chunk *c) override;
  bool save_chunk(int i, const bwry22_bridge::Chunk &c) override;

 protected:
  void publish_sensors_();
  void flush_(bool sync);
  Bwry22Controller *controller_{nullptr};
  bwry22_bridge::Bridge<BWRY22_RADIO_CAP> logic_;
  ApiEventSink sink_;
  int max_nodes_{BWRY22_RADIO_CAP};
  int k_{4};
  int sim_n_{0};
  uint16_t sim_interval_{60};
  uint16_t sim_taps_{0};
  bwry22_bridge::SimGen sim_;
  uint32_t last_flush_ms_{0};
  uint32_t last_publish_ms_{0};
  int imported_{-1};
  int corrupt_{0};
  int dropped_entries_{0};
  bool pairing_published_{false};
  BridgePairingSwitch *pairing_switch_{nullptr};
  sensor::Sensor *nodes_sensor_{nullptr};
  sensor::Sensor *discovered_sensor_{nullptr};
  sensor::Sensor *buffers_sensor_{nullptr};
  sensor::Sensor *heap_free_sensor_{nullptr};
  sensor::Sensor *heap_block_sensor_{nullptr};
  sensor::Sensor *dropped_sensor_{nullptr};
  sensor::Sensor *generation_sensor_{nullptr};
  binary_sensor::BinarySensor *table_full_sensor_{nullptr};
  text_sensor::TextSensor *release_sensor_{nullptr};
};
#endif  // USE_BWRY22_BRIDGE

#ifdef USE_BWRY22_SLOT_EXPORT
/// Slot mode: action bwry22_slot_export -> one `slot` event per used slot + `slot_export_done` (for the future
/// slot-pool-migration). Opt-in (slot_export: true) so the production YAML keeps its action list.
class Bwry22SlotExport : public Component, public api::CustomAPIDevice {
 public:
  void set_controller(Bwry22Controller *c) { this->controller_ = c; }
  void setup() override;
  void loop() override;
  void on_export();

 protected:
  Bwry22Controller *controller_{nullptr};
  bwry22_bridge::EventQueue events_{32};
  ApiEventSink sink_;
};
#endif

}  // namespace esphome::bwry22

#endif
