// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Bridge front (bwry22: mode: bridge) + slot export: ESPHome adapter of bwry22_bridge_proto.h. See bwry22_bridge.h.
#include "bwry22_bridge.h"
#include "bwry22_pipeline.h"

#if defined(USE_ESP32) && (defined(USE_BWRY22_BRIDGE) || defined(USE_BWRY22_SLOT_EXPORT))

#include <cinttypes>

#include "esphome/core/application.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esp_heap_caps.h"

namespace esphome::bwry22 {

static const char *const TAG = "bwry22.bridge";

#ifdef USE_BWRY22_BRIDGE
static constexpr uint32_t HDR_KEY = 0x5A425248u;    // "ZBRH" - fixed preference keys (never derived from names)
static constexpr uint32_t CHUNK_KEY = 0x5A424300u;  // + chunk index
static constexpr uint32_t FLUSH_PERIOD_MS = 10000;  // settings / firmware state: lazy write
static constexpr uint32_t PUBLISH_PERIOD_MS = 10000;
static constexpr size_t HEAP_MIN = 40 * 1024;  // budget: refuse a new entry / NFC buffer below this free heap

void BridgePairingSwitch::write_state(bool state) { this->bridge_->on_pairing(state); }

// ---- Store (NVS)
bool Bwry22Bridge::load_header(bwry22_bridge::Header *h) {
  auto p = global_preferences->make_preference<bwry22_bridge::Header>(HDR_KEY, true);
  return p.load(h);
}
bool Bwry22Bridge::save_header(const bwry22_bridge::Header &h) {
  auto p = global_preferences->make_preference<bwry22_bridge::Header>(HDR_KEY, true);
  return p.save(&h);
}
bool Bwry22Bridge::load_chunk(int i, bwry22_bridge::Chunk *c) {
  auto p = global_preferences->make_preference<bwry22_bridge::Chunk>(CHUNK_KEY + (uint32_t) i, true);
  return p.load(c);
}
bool Bwry22Bridge::save_chunk(int i, const bwry22_bridge::Chunk &c) {
  auto p = global_preferences->make_preference<bwry22_bridge::Chunk>(CHUNK_KEY + (uint32_t) i, true);
  return p.save(&c);
}

bool Bwry22Bridge::heap_ok() const { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= HEAP_MIN; }

void Bwry22Bridge::assign(int idx, const uint8_t *eui, bool image_enabled) {
  this->controller_->bridge_assign(idx, eui, image_enabled);
}
void Bwry22Bridge::release(int idx) { this->controller_->bridge_release(idx); }

void Bwry22Bridge::setup() {
  this->logic_.set_radio(this);
  this->controller_->attach_bridge(this, this->max_nodes_);
  // table (NVS) + first-start import of the slot table (read only)
  const auto r = this->logic_.table.load(*this, this->max_nodes_, &this->corrupt_, &this->dropped_entries_);
  if (r == bwry22_bridge::LOAD_FRESH) {
    static bwry22_slots::Table slots;  // static: 400 B off the loop task stack
    memset(&slots, 0, sizeof(slots));
    auto sp = global_preferences->make_preference<bwry22_slots::Table>(bwry22_slots::PREF_KEY, true);
    const bool have = sp.load(&slots) && slots.magic == bwry22_slots::TABLE_MAGIC;
    this->imported_ = this->logic_.table.import_slots(have ? &slots : nullptr);
    this->flush_(true);
    ESP_LOGI(TAG, "bridge table created; %d node(s) imported from the slot table (%s, left unchanged)",
             this->imported_, have ? "found" : "none");
  } else {
    if (this->corrupt_ || this->dropped_entries_)
      this->flush_(true);
    ESP_LOGI(TAG, "bridge table loaded: %d of %d entries, generation %" PRIu32 "%s", this->logic_.table.count(),
             this->logic_.table.max_nodes(), this->logic_.table.generation(),
             this->corrupt_ ? " - DAMAGED CHUNK(S) DROPPED" : "");
  }
  // frame buffer pool: K x 5512 B internal RAM, allocated once (the radio ISR serves BLOCKs from it)
  uint8_t *bufs[bwry22_bridge::FramePool::MAX_K] = {};
  int k = 0;
  RAMAllocator<uint8_t> alloc(RAMAllocator<uint8_t>::ALLOC_INTERNAL);
  for (; k < this->k_ && k < bwry22_bridge::FramePool::MAX_K; k++) {
    bufs[k] = alloc.allocate(bwry22_bridge::FRAME_BYTES);
    if (bufs[k] == nullptr) {
      ESP_LOGE(TAG, "no internal RAM for frame buffer %d of %d", k + 1, this->k_);
      break;
    }
  }
  this->logic_.pool.init(k, bufs);
  this->logic_.start();
  if (this->sim_n_ > 0) {
    this->sim_.init(this->sim_n_, this->sim_interval_, this->sim_taps_, millis());
    ESP_LOGW(TAG, "bench_sim: %d virtual displays every %u s (bench only)", this->sim_n_, this->sim_interval_);
  }
  // contract proto 1 actions (names in HA: esphome.<device>_bwry22_*)
  this->register_service(&Bwry22Bridge::on_adopt, "bwry22_adopt", {"eui"});
  this->register_service(&Bwry22Bridge::on_remove, "bwry22_remove", {"eui"});
  this->register_service(&Bwry22Bridge::on_set_node, "bwry22_set_node", {"eui", "interval", "image", "auto_update"});
  this->register_service(&Bwry22Bridge::on_led, "bwry22_led", {"eui", "mask", "ms"});
  this->register_service(&Bwry22Bridge::on_set_nfc, "bwry22_set_nfc", {"eui", "mode", "url", "state", "min_interval"});
  this->register_service(&Bwry22Bridge::on_set_tap, "bwry22_set_tap", {"eui", "enable", "feedback"});
  this->register_service(&Bwry22Bridge::on_put_frame, "bwry22_put_frame", {"eui", "crc", "offset", "data"});
  this->register_service(&Bwry22Bridge::on_fw_install, "bwry22_fw_install", {"eui", "force"});
  this->register_service(&Bwry22Bridge::on_pairing_action, "bwry22_pairing", {"enable"});
  this->register_service(&Bwry22Bridge::on_sync, "bwry22_sync", {"nonce"});
  if (this->pairing_switch_ != nullptr)
    this->pairing_switch_->publish_state(false);
  if (this->release_sensor_ != nullptr)
    this->release_sensor_->publish_state(this->has_fw() ? std::to_string(this->fw_version()) : std::string("none"));
  this->publish_sensors_();
}

void Bwry22Bridge::flush_(bool sync) {
  if (!this->logic_.table.dirty())
    return;
  if (this->logic_.table.flush(*this) < 0)
    ESP_LOGE(TAG, "bridge table: saving to flash failed");
  if (sync)
    global_preferences->sync();
  this->last_flush_ms_ = millis();
}

void Bwry22Bridge::loop() {
  const uint32_t now = millis();
  if (this->sim_n_ > 0) {
    RadioEvent ev[8];
    const int n = this->sim_.tick(now, ev, 8);
    for (int i = 0; i < n; i++) {
      ev[i].node_idx = (int16_t) this->logic_.table.find(ev[i].eui);
      if (ev[i].node_idx >= 0) {
        this->controller_->bridge_sim_heard(ev[i]);  // virtual display = heard: no hunt windows for it
        this->logic_.on_radio(ev[i], now);
      } else {
        this->logic_.on_unknown_checkin(ev[i], now);
      }
    }
  }
  this->logic_.loop(now);
  this->logic_.events.drain(this->sink_);
  if (this->logic_.pairing() != this->pairing_published_) {
    this->pairing_published_ = this->logic_.pairing();
    this->controller_->set_bridge_pairing(this->pairing_published_);
    if (this->pairing_switch_ != nullptr)
      this->pairing_switch_->publish_state(this->pairing_published_);
  }
  if (this->logic_.take_flush_now())
    this->flush_(true);  // add / remove: written and synced right away
  else if (now - this->last_flush_ms_ >= FLUSH_PERIOD_MS)
    this->flush_(false);  // settings / firmware state: with ESPHome's regular preference sync
  if (now - this->last_publish_ms_ >= PUBLISH_PERIOD_MS)
    this->publish_sensors_();
}

void Bwry22Bridge::publish_sensors_() {
  this->last_publish_ms_ = millis();
  if (this->nodes_sensor_ != nullptr)
    this->nodes_sensor_->publish_state(this->logic_.table.count());
  if (this->discovered_sensor_ != nullptr)
    this->discovered_sensor_->publish_state(this->logic_.discovered.size());
  if (this->buffers_sensor_ != nullptr)
    this->buffers_sensor_->publish_state(this->logic_.pool.used());
  if (this->heap_free_sensor_ != nullptr)
    this->heap_free_sensor_->publish_state(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  if (this->heap_block_sensor_ != nullptr)
    this->heap_block_sensor_->publish_state(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  if (this->dropped_sensor_ != nullptr)
    this->dropped_sensor_->publish_state(this->logic_.events.dropped());
  if (this->generation_sensor_ != nullptr)
    this->generation_sensor_->publish_state(this->logic_.table.generation());
  if (this->table_full_sensor_ != nullptr)
    this->table_full_sensor_->publish_state(this->logic_.table_full());
}

void Bwry22Bridge::dump_config() {
  ESP_LOGCONFIG(TAG,
                "BWRY 2.2 HA bridge mode (contract proto %d):\n"
                "  Table: %d of %d entries, generation %" PRIu32 ", %s\n"
                "  Frame buffers: %d x %u B\n"
                "  Event queue: %u\n"
                "  bench_sim: %d",
                bwry22_bridge::PROTO, this->logic_.table.count(), this->logic_.table.max_nodes(),
                this->logic_.table.generation(),
                this->imported_ >= 0 ? "created at this boot (slot table imported)" : "loaded",
                this->logic_.pool.capacity(), (unsigned) bwry22_bridge::FRAME_BYTES,
                (unsigned) this->logic_.events.capacity(), this->sim_n_);
}

void Bwry22Bridge::on_pairing(bool on) { this->logic_.set_pairing(on ? 1 : 0, millis()); }
void Bwry22Bridge::on_adopt(std::string eui) { this->logic_.adopt(eui); }
void Bwry22Bridge::on_remove(std::string eui) { this->logic_.remove(eui); }
void Bwry22Bridge::on_set_node(std::string eui, int32_t interval, int32_t image, int32_t auto_update) {
  this->logic_.set_node(eui, interval, image, auto_update);
}
void Bwry22Bridge::on_led(std::string eui, int32_t mask, int32_t ms) { this->logic_.led(eui, mask, ms); }
void Bwry22Bridge::on_set_nfc(std::string eui, int32_t mode, std::string url, std::string state, int32_t min_interval) {
  this->logic_.set_nfc(eui, mode, url, state, min_interval, millis());
}
void Bwry22Bridge::on_set_tap(std::string eui, int32_t enable, int32_t feedback) {
  this->logic_.set_tap(eui, enable, feedback);
}
void Bwry22Bridge::on_put_frame(std::string eui, std::string crc, int32_t offset, std::string data) {
  this->logic_.put_frame(eui, crc, offset, data, millis());
}
void Bwry22Bridge::on_fw_install(std::string eui, int32_t force) { this->logic_.fw_install(eui, force, millis()); }
void Bwry22Bridge::on_pairing_action(int32_t enable) { this->logic_.set_pairing(enable, millis()); }
void Bwry22Bridge::on_sync(int32_t nonce) { this->logic_.sync(nonce); }
#endif  // USE_BWRY22_BRIDGE

#ifdef USE_BWRY22_SLOT_EXPORT
void Bwry22SlotExport::setup() { this->register_service(&Bwry22SlotExport::on_export, "bwry22_slot_export"); }

void Bwry22SlotExport::on_export() {
  int n = 0;
  for (int i = 0; i < this->controller_->max_nodes(); i++) {
    Bwry22Node *node = this->controller_->node_at(i);
    if (node == nullptr || !node->is_assigned())
      continue;
    const char *source = "text";
    std::string url;
    uint16_t period = 0;
#ifdef USE_BWRY22_CONTENT
    if (node->content() != nullptr) {  // content_sources: slot index = slot number - 1
      const int idx = node->get_slot() - 1;
      source = node->content()->export_source(idx);
      url = node->content()->export_url(idx);
      period = node->content()->export_period(idx);
    }
#endif
    this->events_.push(bwry22_bridge::EV_SLOT, node->get_eui_str(),
                       bwry22_bridge::slot_fields(node->get_slot(), node->get_name(), node->line(0), node->line(1),
                                                  node->line(2), node->accent_name(), node->interval_value(),
                                                  node->nfc_mode_index(), node->nfc_text(NFC_TEXT_URL),
                                                  node->nfc_text(NFC_TEXT_STATE), node->tap_on(), node->auto_update(),
                                                  source, url, period));
    n++;
  }
  this->events_.push(bwry22_bridge::EV_SLOT_EXPORT_DONE, "", {{"count", std::to_string(n)}});
  ESP_LOGI(TAG, "slot export: %d slot(s)", n);
}

void Bwry22SlotExport::loop() { this->events_.drain(this->sink_); }
#endif  // USE_BWRY22_SLOT_EXPORT

}  // namespace esphome::bwry22

#endif
