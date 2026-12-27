// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// ESPHome external component: BWRY 2.2 HA controller (KZL protocol) (protocol v1, docs/protocol-v1.md).
// Own implementation; no OpenEPaperLink code.
//
// Slot pool: the controller has max_nodes slots, each an ESPHome sub-device ("BWRY 2.2 HA <n>") with the
// complete per-node entity set. Which display node (EUI-64) sits in which slot is decided at run time
// (pairing mode / "Add node EUI" / YAML pre-seed) and kept in the preferences (NVS), see bwry22_slots.h.
#pragma once

#include <string>

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "esphome/core/color.h"
#include "esphome/core/preferences.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/number/number.h"
#include "esphome/components/button/button.h"
#include "esphome/components/text/text.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/select/select.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/event/event.h"
#include "esphome/components/light/light_output.h"
#include "esphome/components/light/light_state.h"
#include "esphome/components/update/update_entity.h"
#ifdef USE_TIME
#include "esphome/components/time/real_time_clock.h"
#endif

#include "bwry22_image.h"
#include "bwry22_nfc.h"
#include "bwry22_tap.h"
#include "bwry22_slots.h"
#include "bwry22_core.h"
#include "bwry22_sched.h"
#include "bwry22_radio.h"

namespace esphome::bwry22 {

class Bwry22Controller;
class Bwry22Node;
class Bwry22Bridge;
#ifdef USE_BWRY22_CONTENT
class Bwry22Content;
#endif

#ifndef BWRY22_RADIO_NODES
#define BWRY22_RADIO_NODES 16
#endif
/// Capacity of the radio tables (shared core): max_nodes of the selected mode, set by the codegen.
static constexpr int BWRY22_RADIO_CAP = BWRY22_RADIO_NODES;
static_assert(BWRY22_RADIO_CAP >= 1 && BWRY22_RADIO_CAP <= 256, "BWRY22_RADIO_NODES out of range");
static_assert(bwry22_core::FAIL_ROLLBACK == bwry22_slots::FAIL_ROLLBACK && bwry22_core::FAIL_ERRORS == bwry22_slots::FAIL_ERRORS,
              "fail kinds of the slot table and the core differ");
static constexpr size_t BWRY22_TEXT_MAX = 48;  // bytes per text line (UTF-8)

/// Something that can render a node's image (the bwry22 display platform). render_for() draws the node's
/// content and calls node->submit_image() synchronously.
class NodeRenderer {
 public:
  virtual void render_for(Bwry22Node *node) = 0;
};

// ---------------------------------------------------------------- entities
enum NumberKind : uint8_t { NUM_INTERVAL = 0, NUM_LED_DURATION, NUM_MIN_REFRESH, NUM_NFC_MIN_INTERVAL, NUM_COUNT };

/// Restores an entity preference; falls back to keys of the entity's pre-slot-pool name (migration), then
/// copies the value to the current key.
template<typename T> bool restore_with_legacy(ESPPreferenceObject &pref, T *value, const uint32_t *legacy, int n_legacy) {
  if (pref.load(value))
    return true;
  for (int i = 0; i < n_legacy; i++) {
    if (legacy[i] == 0)
      continue;
    auto old = global_preferences->make_preference<T>(legacy[i]);
    if (old.load(value)) {
      pref.save(value);
      return true;
    }
  }
  return false;
}

/// Base for per-node entities with persisted state (legacy preference keys for the migration).
class LegacyPrefs {
 public:
  void set_legacy_keys(uint32_t a, uint32_t b, uint32_t c) {
    this->legacy_[0] = a;
    this->legacy_[1] = b;
    this->legacy_[2] = c;
  }

 protected:
  uint32_t legacy_[3]{};
};

class NodeNumber : public number::Number, public LegacyPrefs {
 public:
  void set_node(Bwry22Node *node, uint8_t kind) {
    this->node_ = node;
    this->kind_ = kind;
  }
  void set_initial_value(float v) { this->initial_ = v; }
  void restore();

 protected:
  void control(float value) override;
  Bwry22Node *node_{nullptr};
  uint8_t kind_{0};
  float initial_{0};
  ESPPreferenceObject pref_;
};

class NodeText : public text::Text, public LegacyPrefs {
 public:
  void set_node(Bwry22Node *node) { this->node_ = node; }
  void set_initial_value(const char *v) { this->initial_ = v; }
  void restore();
  /// Free slot: empty line, persisted.
  void clear();

 protected:
  void control(const std::string &value) override;
  void store_(const std::string &v);
  Bwry22Node *node_{nullptr};
  const char *initial_{""};
  ESPPreferenceObject pref_;
};

class NodeSelect : public select::Select, public LegacyPrefs {
 public:
  void set_node(Bwry22Node *node) { this->node_ = node; }
  void set_initial_index(uint8_t i) { this->initial_ = i; }
  void restore();
  void reset();
  uint8_t index() const { return this->index_; }

 protected:
  void control(size_t index) override;
  Bwry22Node *node_{nullptr};
  uint8_t initial_{0};
  uint8_t index_{0};
  ESPPreferenceObject pref_;
};

/// "NFC record" select (bwry22_nfc::Mode order). Persisted; a change rebuilds the slot's NFC record.
class NfcSelect : public select::Select {
 public:
  void set_node(Bwry22Node *node) { this->node_ = node; }
  void set_initial_index(uint8_t i) { this->initial_ = i; }
  void restore();
  uint8_t index() const { return this->index_; }

 protected:
  void control(size_t index) override;
  Bwry22Node *node_{nullptr};
  uint8_t initial_{0};
  uint8_t index_{0};
  ESPPreferenceObject pref_;
};

enum NfcTextKind : uint8_t { NFC_TEXT_URL = 0, NFC_TEXT_STATE = 1 };

/// "NFC custom URL" / "NFC state" texts (persisted, up to bwry22_nfc::URL_MAX bytes).
class NfcText : public text::Text {
 public:
  void set_node(Bwry22Node *node, uint8_t kind) {
    this->node_ = node;
    this->kind_ = kind;
  }
  void set_initial_value(const char *v) { this->initial_ = v; }
  void restore();

 protected:
  void control(const std::string &value) override;
  Bwry22Node *node_{nullptr};
  uint8_t kind_{NFC_TEXT_URL};
  const char *initial_{""};
  ESPPreferenceObject pref_;
};

/// Per-node firmware update entity: installed = fw_version from the node's check-ins (cached in NVS across
/// controller restarts), latest = the release embedded in this controller build (bwry22: node_firmware:).
/// Install = offer it on the next check-in (latched when pressed before the first check-in).
class NodeUpdate : public update::UpdateEntity {
 public:
  void set_node(Bwry22Node *node) { this->node_ = node; }
  void perform(bool force) override;
  void check() override;
  /// Publish a new state (only when something changed).
  void set(update::UpdateState st, const std::string &installed, const std::string &latest, const char *title,
           const std::string &summary, bool has_progress, float progress);

 protected:
  Bwry22Node *node_{nullptr};
};

enum ButtonKind : uint8_t { BTN_REFRESH = 0, BTN_REMOVE = 1, BTN_IDENTIFY = 2 };

class NodeButton : public button::Button {
 public:
  void set_node(Bwry22Node *node, uint8_t kind) {
    this->node_ = node;
    this->kind_ = kind;
  }

 protected:
  void press_action() override;
  Bwry22Node *node_{nullptr};
  uint8_t kind_{BTN_REFRESH};
};

enum LedKind : uint8_t { LED_RGB = 0, LED_WHITE = 1 };

class NodeLedOutput : public light::LightOutput {
 public:
  NodeLedOutput(Bwry22Node *node, uint8_t kind) : node_(node), kind_(kind) {}
  light::LightTraits get_traits() override;
  void setup_state(light::LightState *state) override { this->state_ = state; }
  void write_state(light::LightState *state) override;
  light::LightState *get_state() { return this->state_; }

 protected:
  Bwry22Node *node_;
  uint8_t kind_;
  light::LightState *state_{nullptr};
};

enum NodeSwitchKind : uint8_t { SW_NFC_TAP = 0, SW_NFC_TAP_FEEDBACK = 1, SW_COUNT };

/// Per-slot config switches "NFC tap" / "NFC tap feedback" (state restored by the slot, restore_mode from YAML).
class NodeSwitch : public switch_::Switch {
 public:
  void set_node(Bwry22Node *node, uint8_t kind) {
    this->node_ = node;
    this->kind_ = kind;
  }

 protected:
  void write_state(bool state) override;
  Bwry22Node *node_{nullptr};
  uint8_t kind_{SW_NFC_TAP};
};

// ---- controller entities (main device)
class PairingSwitch : public switch_::Switch {
 public:
  void set_controller(Bwry22Controller *c) { this->controller_ = c; }

 protected:
  void write_state(bool state) override;
  Bwry22Controller *controller_{nullptr};
};

class AddNodeText : public text::Text {
 public:
  void set_controller(Bwry22Controller *c) { this->controller_ = c; }

 protected:
  void control(const std::string &value) override;
  Bwry22Controller *controller_{nullptr};
};

// ---------------------------------------------------------------- node (one slot)
class Bwry22Node : public Component, public bwry22_core::FwSink {
 public:
  void set_controller(Bwry22Controller *controller) { this->controller_ = controller; }
  /// YAML pre-seed (bwry22: nodes: eui:), 0 = none.
  void set_seed_eui(uint64_t eui);
  void set_slot(uint8_t slot) { this->slot_ = slot; }
  void set_name(const char *name) { this->name_ = name; }
  void set_image_transfer(bool en) { this->image_transfer_ = en; }

  void set_battery_voltage_sensor(sensor::Sensor *s) { this->battery_voltage_ = s; }
  void set_battery_level_sensor(sensor::Sensor *s) { this->battery_level_ = s; }
  void set_temperature_sensor(sensor::Sensor *s) { this->temperature_ = s; }
  void set_rssi_sensor(sensor::Sensor *s) { this->rssi_ = s; }
  void set_last_seen_sensor(sensor::Sensor *s, bool timestamp) {
    this->last_seen_ = s;
    this->last_seen_timestamp_ = timestamp;
  }
  void set_checkin_count_sensor(sensor::Sensor *s) { this->checkin_count_ = s; }
  void set_up_to_date_binary_sensor(binary_sensor::BinarySensor *s) { this->up_to_date_ = s; }
  void set_rollback_binary_sensor(binary_sensor::BinarySensor *s) { this->rollback_ = s; }
  void set_eui_text_sensor(text_sensor::TextSensor *s) { this->eui_sensor_ = s; }
  void set_number(uint8_t kind, NodeNumber *n) { this->numbers_[kind] = n; }
  void set_line_text(uint8_t i, NodeText *t) { this->lines_[i] = t; }
  void set_accent_select(NodeSelect *s) { this->accent_ = s; }
  void set_led_output(uint8_t kind, NodeLedOutput *o) { this->leds_[kind] = o; }
  void set_update(NodeUpdate *u) { this->update_ = u; }
  // NFC record (change nfc-dynamic-ndef); nfc: false in YAML = none of these entities, no NFC buffer
  void set_nfc_enabled(bool en) { this->nfc_enabled_ = en; }
  void set_nfc_mode_select(NfcSelect *s) { this->nfc_mode_ = s; }
  void set_nfc_text(uint8_t kind, NfcText *t) { this->nfc_texts_[kind] = t; }
  void set_nfc_status_text_sensor(text_sensor::TextSensor *s) { this->nfc_status_ = s; }
  void set_nfc_writes_sensor(sensor::Sensor *s) { this->nfc_writes_sensor_ = s; }
  // NFC tap event (change nfc-tap-event, display fw >= 0x0008)
  void set_nfc_tap_event(event::Event *e) { this->tap_event_ = e; }
  void set_switch(uint8_t kind, NodeSwitch *s) { this->switches_[kind] = s; }
  void set_auto_update(bool v) { this->core_.fw.auto_update = v; }
  /// Display that renders only this node (display: platform: bwry22, node_id:). Without one the controller's
  /// shared display (display: platform: bwry22 without node_id) renders this slot.
  void set_display(NodeRenderer *d) { this->display_ = d; }

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  // ---- for display lambdas
  /// Slot / sub-device name from YAML ("BWRY 2.2 HA <n>"; a rename in Home Assistant is not visible here).
  const char *get_name() const { return this->name_; }
  /// EUI-64 of the node in this slot ("" when the slot is free).
  const char *get_eui_str() const { return this->eui_str_; }
  uint8_t get_slot() const { return this->slot_; }
  bool is_assigned() const { return this->assigned_; }
  /// Text line i (0..2) as entered in Home Assistant.
  std::string line(int i) const;
  /// Accent colour as chosen by the "accent colour" select (red / yellow / black).
  Color accent_color() const;
  const char *accent_name() const;
  /// Settings for the slot export (bwry22_slot_export).
  uint16_t interval_value() const;
  uint8_t nfc_mode_index() const;
  std::string nfc_text(uint8_t kind) const;
  bool tap_on() const { return this->tap_on_; }
  bool auto_update() const { return this->core_.fw.auto_update; }
  /// Last reported values (NAN / 0 when unknown).
  float battery_voltage() const { return this->last_vbat_v_; }
  float temperature() const { return this->last_temp_c_; }

  // ---- internal (controller / entities / display)
  void set_index(int idx) { this->idx_ = idx; }
  int get_index() const { return this->idx_; }
  const uint8_t *seed_eui_le() const { return this->seed_eui_le_; }
  bool image_transfer() const { return this->image_transfer_; }
  /// Controller: slot got a node (at boot from NVS, or freshly paired).
  void on_assigned(const uint8_t *eui_le, bool fresh);
  /// Controller: slot was freed.
  void on_released();
  void on_event(const RadioEvent &e);
  void on_number(uint8_t kind, float value);
  void on_content_changed();
  void on_button(uint8_t kind);
  void on_led_write(uint8_t kind, light::LightState *state);
  /// Rendered frame for this node (display buffer, only valid during the call).
  void submit_image(const uint8_t *frame, uint32_t crc);
  void on_update_install(bool force);
  void publish_update_();
  void on_nfc_changed();
  void on_switch(uint8_t kind, bool state);
  /// Controller scheduler: this slot wants tap listen windows (taps on + tap-capable display).
  bool tap_listen_wanted() const;
  // bwry22_core::FwSink
  void fw_wanted(bool on) override;
  void fw_store() override { this->fw_store_(); }
#ifdef USE_BWRY22_CONTENT
  // ---- image pipeline (content_sources:, bwry22_pipeline.h)
  void set_content(Bwry22Content *c) { this->content_ = c; }
  Bwry22Content *content() const { return this->content_; }
  bool has_commit() const { return this->have_commit_; }
  uint32_t committed_crc() const { return this->committed_crc_; }
  /// The pipeline has a new frame for this slot: render (= hand it over) soon.
  void content_changed() { this->on_content_changed(); }
  /// The next submitted frame is offered even when identical (Skip unchanged off).
  void force_next() { this->force_next_ = true; }
  /// Render again from the committed frame (image source without a new frame: Refresh pressed, accent changed).
  void resubmit_committed() { this->submit_image(this->img_buf_, this->committed_crc_); }
#endif

 protected:
  void activate_(bool fresh);
  void schedule_render_(uint32_t delay_ms);
  void render_now_();
  bool commit_(const uint8_t *frame);
  void push_led_();
  void publish_up_to_date_();
  void publish_rollback_();
  void reset_runtime_();
  void publish_empty_();
  bool rollback_active_() const;

  Bwry22Controller *controller_{nullptr};
  NodeRenderer *display_{nullptr};
  int idx_{-1};
  uint8_t slot_{0};
  uint8_t seed_eui_le_[8]{};
  bool assigned_{false};
  uint8_t eui_le_[8]{};
  char eui_str_[17]{};
  const char *name_{""};
  bool image_transfer_{true};

  sensor::Sensor *battery_voltage_{nullptr};
  sensor::Sensor *battery_level_{nullptr};
  sensor::Sensor *temperature_{nullptr};
  sensor::Sensor *rssi_{nullptr};
  sensor::Sensor *last_seen_{nullptr};
  bool last_seen_timestamp_{false};
  sensor::Sensor *checkin_count_{nullptr};
  binary_sensor::BinarySensor *up_to_date_{nullptr};
  binary_sensor::BinarySensor *rollback_{nullptr};
  text_sensor::TextSensor *eui_sensor_{nullptr};
  NodeNumber *numbers_[NUM_COUNT]{};
  NodeText *lines_[3]{};
  NodeSelect *accent_{nullptr};
  NodeLedOutput *leds_[2]{};
  NodeUpdate *update_{nullptr};
  bwry22_core::NodeCore core_;  // shared core: check-ins, firmware, NFC write policy, taps

  // NFC record (v1.2)
  void nfc_setup_();
  void nfc_activate_();
  void nfc_rebuild_();
  void nfc_service_(bool force_status);
  void nfc_on_event_(const RadioEvent &e);
  void nfc_store_();
  bool nfc_enabled_{true};
  NfcSelect *nfc_mode_{nullptr};
  NfcText *nfc_texts_[2]{};
  text_sensor::TextSensor *nfc_status_{nullptr};
  sensor::Sensor *nfc_writes_sensor_{nullptr};
  uint8_t *nfc_buf_{nullptr};  // radio copy (internal RAM): the ISR serves BLOCKs from it while published
  uint8_t nfc_img_[bwry22_nfc::IMG_LEN]{};
  uint32_t nfc_img_crc_{0};
  bool nfc_keep_{false};
  std::string nfc_content_err_;
  uint32_t nfc_published_crc_{0};
  bwry22_nfc::Persist nfc_persist_{};
  ESPPreferenceObject nfc_pref_;
  std::string nfc_status_last_;
  uint32_t nfc_status_ms_{0};

  // NFC tap event
  void tap_setup_();
  void tap_push_config_();
  void tap_on_event_(const RadioEvent &e);
  event::Event *tap_event_{nullptr};
  NodeSwitch *switches_[SW_COUNT]{};
  bool tap_on_{true};
  bool tap_feedback_{false};
  uint32_t taps_{0};

  // firmware update (v1.1): state machine in core_.fw
  void fw_request_(bool on, const char *why);
  void fw_store_();
  uint32_t fw_progress_ms_{0};
  // status
  bool fw_warned_{false};
  float last_vbat_v_{NAN};
  float last_temp_c_{NAN};
  uint32_t last_seen_publish_ms_{0};

  // LED pulse state
  bool led_on_[2]{false, false};
  uint8_t led_req_mask_[2]{0, 0};
  uint16_t led_ms_{1000};

  // image pipeline: the display renders into its (possibly shared) buffer and calls submit_image(); a commit
  // copies the frame into the controller's spare buffer, hands it to the radio (pointer swap under the lock)
  // and keeps it; the node's previous buffer becomes the spare. A frame held back by the min refresh interval
  // is not kept: the node re-renders when the interval has passed.
  uint8_t *img_buf_{nullptr};
  uint32_t committed_crc_{0};
  uint32_t staged_crc_{0};
  bool staged_{false};
  bool staged_logged_{false};
  bool render_pending_{false};
  bool force_next_{false};
  uint32_t last_commit_ms_{0};
  bool have_commit_{false};
  uint32_t min_refresh_ms_{60000};
#ifdef USE_BWRY22_CONTENT
  Bwry22Content *content_{nullptr};
#endif
};

// ---------------------------------------------------------------- controller
class Bwry22Controller : public Component {
 public:
  void set_channel(uint8_t ch) { this->channel_ = ch; }
  void set_pan_id(uint16_t pan) { this->pan_id_ = pan; }
  void set_tx_power(int8_t dbm) { this->tx_power_ = dbm; }
  void set_coex_rx_priority(uint8_t p) { this->coex_rx_prio_ = p; }
  void set_coex_txrx_priority(uint8_t p) { this->coex_txrx_prio_ = p; }
  void set_coex_hunt_priority(uint8_t p) { this->coex_hunt_prio_ = p; }
#ifdef USE_TIME
  void set_time(time::RealTimeClock *t) { this->time_ = t; }
  time::RealTimeClock *get_time() { return this->time_; }
#endif
  void register_node(Bwry22Node *node);
  void set_pause_without_wifi(bool v) { this->pause_without_wifi_ = v; }
  void set_pairing_timeout(uint32_t ms) { this->pairing_timeout_ms_ = ms; }
  void set_pairing_switch(PairingSwitch *s) { this->pairing_switch_ = s; }
  void set_discovered_text_sensor(text_sensor::TextSensor *s) { this->discovered_sensor_ = s; }
  void set_status_text_sensor(text_sensor::TextSensor *s) { this->status_sensor_ = s; }
  /// "Last reset" diagnostic: reset reason + crash breadcrumb of the previous run (bwry22_crumb.h)
  void set_last_reset_text_sensor(text_sensor::TextSensor *s) { this->last_reset_sensor_ = s; }
  void set_add_node_text(AddNodeText *t) { this->add_node_text_ = t; }
  void set_shared_display(NodeRenderer *d) { this->shared_display_ = d; }
  NodeRenderer *shared_display() const { return this->shared_display_; }

  void setup() override;
  void loop() override;
  void dump_config() override;
  /// Software restart (OTA, Restart button): keep the check-in predictions in RTC memory (hunt fix).
  void on_shutdown() override;
  // After Wi-Fi so the coexistence arbiter is enabled with the Wi-Fi stack already initialised.
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  // ---- slot pool (Home Assistant / YAML lambdas / API actions)
  /// Pairing mode: unknown nodes that check in are adopted into the first free slot. Turns itself off after
  /// pairing_timeout.
  void set_pairing(bool on);
  bool pairing() const { return this->pairing_; }
  /// Adopt a node by EUI ("0123456789abcdef", optional " <slot>" / "@<slot>", 1-based). Returns true on success.
  bool adopt_eui(const std::string &text);
  /// Free a slot (1-based). Returns true if the slot held a node.
  bool remove_slot(int slot);
  int max_nodes() const { return this->n_nodes_; }
  Bwry22Node *node_at(int idx) const { return idx >= 0 && idx < this->n_nodes_ ? this->nodes_[idx] : nullptr; }

  // ---- internal
  /// Load the slot table from NVS (once; called from the first node setup()).
  void load_slots();
  void release_node(int idx);
  void store_fw_state(int idx, uint16_t fw, uint8_t ota, uint16_t failed, uint8_t fail_kind);
  const bwry22_slots::SlotRecord *slot_record(int idx) const;
  uint8_t *take_spare_buffer();
  void give_spare_buffer(uint8_t *buf);

  // ---- task-context API used by nodes (all take the radio lock)
  void queue_led(int idx, uint8_t mask, uint16_t ms);
  void set_interval(int idx, uint16_t seconds);
  void publish_image(int idx, const uint8_t *frame, uint32_t crc, uint16_t len);
  void force_offer(int idx);
  void set_image_enabled(int idx, bool en);
  /// NFC record to offer (v1.2 action 4): copies img (176 B) into dst (the node's radio buffer) with the slot
  /// unpublished meanwhile; img = nullptr / crc = 0 withdraws the offer.
  void publish_nfc(int idx, uint8_t *dst, const uint8_t *img, uint32_t crc);
  void set_nfc_state_format(uint8_t f) { this->nfc_state_format_ = f; }
  /// NFC tap (CHECKIN_RSP byte 10 + feedback LED on TAP CHECKINs) of a slot.
  void set_tap_config(int idx, uint8_t cfg, bool feedback);
  /// YAML nfc_tap_listen: tap listen windows allowed at all (default true).
  void set_nfc_tap_listen(bool v) { this->nfc_tap_listen_ = v; }
  uint8_t nfc_state_format() const { return this->nfc_state_format_; }
  // ---- node firmware release embedded at build time (bwry22: node_firmware:)
  void set_node_firmware(uint16_t version, const uint8_t *img_a, uint32_t len_a, uint32_t crc_a, const uint8_t *img_b,
                         uint32_t len_b, uint32_t crc_b);
  bool has_node_firmware() const;
  uint16_t node_firmware_version() const;
  uint32_t node_firmware_len(int slot) const;
  void set_fw_wanted(int idx, bool on);
  /// Hunt cycle hint for an entry whose node interval is known but not set by the controller.
  void set_interval_hint(int idx, uint16_t seconds);
#ifdef USE_BWRY22_CONTENT
  /// Image pipeline: ms until the predicted check-in of slot idx (0 = due/overdue, -1 = not predicted yet).
  int64_t content_next_in_ms(int idx) const;
#endif
#ifdef USE_BWRY22_BRIDGE
  // ---- bridge front (bwry22_bridge.h): table entries 0..n-1 are the radio table entries
  void attach_bridge(Bwry22Bridge *b, int n);
  void bridge_assign(int idx, const uint8_t *eui, bool image_enabled);
  void bridge_release(int idx);
  void set_bridge_pairing(bool on) { this->pairing_ = on; }
  /// bench_sim (bench YAML only): a virtual check-in also updates the listening scheduler exactly like a heard
  /// radio check-in, so virtual displays count as active (prediction windows) instead of being hunted forever.
  void bridge_sim_heard(const RadioEvent &e);
#endif

 protected:
  bool radio_init_();
  void log_stats_();
  void crumb_report_();
  void crumb_tick_(uint32_t now_ms);
  bool wifi_allows_radio_();
  void update_radio_gate_();
  void set_receiver_(bool on);
#ifdef USE_WIFI
  bool start_gw_ping_();
  void log_gw_ping_(const char *phase);
#endif
  uint8_t diag_state_{0};
  bwry22_sched::NodeSched sched_[BWRY22_RADIO_CAP]{};
  // ---- front selected at compile time (slot pool entities / bridge actions + events); the radio core above
  // talks to it only through these
  bool front_used_(int idx) const;
  const uint8_t *front_eui_(int idx) const;
  void front_event_(const RadioEvent &e);
  bool front_tap_wanted_(int idx) const;
#ifdef USE_BWRY22_BRIDGE
  Bwry22Bridge *bridge_{nullptr};
#endif
  bwry22_sched::Planner planner_;
  HighFrequencyLoopRequester high_freq_;  // continuous loop close to a listen-window edge
  uint8_t sched_level_{0};
  uint32_t stall_count_{0};  // loop stalls covered by the stall guard since the last log line
  // crash diagnostics (incident 2026-12-26)
  std::string last_reset_;
  bool last_reset_abnormal_{false};
  text_sensor::TextSensor *last_reset_sensor_{nullptr};
  uint32_t crumb_ms_{0};
  uint32_t crumb_n_{0};
  void sched_on_event_(const RadioEvent &e, int64_t now);
  void sched_update_(int64_t now);
  void sched_restore_();

  // slot pool
  void radio_assign_(int idx, const uint8_t *eui);
  void radio_release_(int idx);
  void save_slots_(bool sync);
  void on_unknown_checkin_(RadioEvent &e);
  bool adopt_(const uint8_t *eui, int slot, const char *how);
  void publish_status_(const std::string &msg);
  void publish_discovered_();
  bwry22_slots::SlotTable slots_;
  bwry22_slots::DiscoveredList discovered_;
  ESPPreferenceObject slots_pref_;
  bool slots_loaded_{false};
  bool pairing_{false};
  uint32_t pairing_timeout_ms_{300000};
  PairingSwitch *pairing_switch_{nullptr};
  text_sensor::TextSensor *discovered_sensor_{nullptr};
  text_sensor::TextSensor *status_sensor_{nullptr};
  AddNodeText *add_node_text_{nullptr};
  NodeRenderer *shared_display_{nullptr};
  uint8_t *spare_buf_{nullptr};
  uint32_t last_discovered_expire_ms_{0};

  uint8_t channel_{25};
  uint16_t pan_id_{0x4B4C};
  int8_t tx_power_{5};
  uint8_t coex_rx_prio_{3};    // ieee802154_coex_event_t: 1 high, 2 middle, 3 low, 4 idle
  uint8_t coex_txrx_prio_{1};
  uint8_t coex_hunt_prio_{2};  // hunt windows: middle (Wi-Fi may preempt), never below coex_rx_prio_
#ifdef USE_TIME
  time::RealTimeClock *time_{nullptr};
#endif
  Bwry22Node *nodes_[bwry22_slots::MAX_SLOTS]{};
  int n_nodes_{0};
  bool radio_ok_{false};
  bool radio_listening_{false};
  bool pause_without_wifi_{true};
  uint32_t last_stats_ms_{0};
  uint8_t nfc_state_format_{bwry22_nfc::STATE_QUERY};
  bool nfc_tap_listen_{true};
  bool tap_high_{false};  // tap listen windows wanted (log only)
  void fw_service_();             // single firmware transfer at a time: active-node bookkeeping
  int fw_active_idx_{-1};
  uint32_t fw_active_ms_{0};
};

}  // namespace esphome::bwry22
