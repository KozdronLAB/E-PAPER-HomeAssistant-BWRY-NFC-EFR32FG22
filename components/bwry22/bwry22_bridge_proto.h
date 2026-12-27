// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Bridge front of the BWRY 2.2 HA controller (bwry22: mode: bridge): contract proto 1
// (docs/deweloper/kontrakt-mostu.md) - action validation and handling, frame buffer pool, event queue that waits for
// every API client, sync series, NFC / tap / node firmware update through the shared per-display core
// (bwry22_core.h). Pure logic: the ESPHome adapter (bwry22_bridge.cpp) connects it to the radio core and the native
// API; tests/test_bwry22_bridge.py runs it on the host.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "bwry22_bridge_table.h"
#include "bwry22_core.h"
#include "bwry22_image.h"
#include "bwry22_nfc.h"
#include "bwry22_radio.h"
#include "bwry22_slots.h"
#include "bwry22_tap.h"

namespace bwry22_bridge {

using esphome::bwry22::RadioEvent;

// ---------------------------------------------------------------- contract proto 1
static constexpr int PROTO = 1;
static constexpr size_t FRAME_BYTES = bwry22_image::FRAME_BYTES;  // 5512
static constexpr uint16_t INTERVAL_MIN = 5, INTERVAL_MAX = 3600;
static constexpr int LED_MS_MAX = 10000;
static constexpr uint32_t FRAME_TIMEOUT_MS = 10000;
static constexpr uint32_t DISCOVERED_REPEAT_MS = 60000;
static constexpr int NFC_BUFFERS_MAX = 16;   // NFC records pending at once (176 B each, budget)
// our limit per event (encoded estimate), far below the API frame; the slot export with the content fields (name 100,
// 3 lines, NFC URL/state, image URL 255) needs ~1.05 KB in the worst case
static constexpr size_t EVENT_SIZE_MAX = 1536;

enum EvType : uint8_t {
  EV_CHECKIN = 0, EV_DISCOVERED, EV_ADOPTED, EV_REMOVED, EV_UPDATED, EV_QUEUED, EV_PAIRING, EV_FRAME, EV_DONE,
  EV_NFC_DONE, EV_TAP, EV_OTA, EV_ERROR, EV_NODE, EV_SYNC_DONE, EV_SLOT, EV_SLOT_EXPORT_DONE, EV_COUNT
};
/// Event names (HA: esphome.bwry22_<name>) - same order as EvType.
static constexpr const char *EV_NAMES[EV_COUNT] = {
    "checkin", "discovered", "adopted", "removed", "updated", "queued", "pairing", "frame", "done",
    "nfc_done", "tap", "ota", "error", "node", "sync_done", "slot", "slot_export_done"};
/// Fields of each event besides proto, seq, eui (contract table "Zdarzenia"); "|" separated.
static constexpr const char *EV_FIELDS[EV_COUNT] = {
    "batt_mv|temp_c|rssi|lqi|crc|fw|ota|interval|nfc_caps|nfc_crc|tap_count|img",
    "fw|rssi",
    "gen|new|origin_slot",
    "gen|origin_slot",
    "gen|changed|cmd",
    "cmd",
    "enable",
    "crc|ms",
    "crc|result",
    "crc|result|blocks|detail",
    "kind|count",
    "state|pct|version",
    "cmd|reason",
    "batt_mv|temp_c|rssi|lqi|crc|fw|ota|interval|nfc_caps|nfc_crc|tap_count|img|last_seen_s|flags|origin_slot|pending",
    "nonce|gen|count|max_nodes|buffers|buffers_used|dropped|caps|fw_release|table_full",
    "slot|name|line1|line2|line3|accent|interval|nfc_mode|nfc_url|nfc_state|tap|auto_update|source|url|period",
    "count"};
/// Events that a full queue may drop (oldest first); everything else is never displaced.
inline bool evictable(uint8_t t) { return t == EV_CHECKIN || t == EV_NODE || t == EV_DISCOVERED; }

// error codes (contract table "Kody błędów")
static constexpr const char *ERR_BAD_EUI = "bad_eui";
static constexpr const char *ERR_UNKNOWN_EUI = "unknown_eui";
static constexpr const char *ERR_TABLE_FULL = "table_full";
static constexpr const char *ERR_BUDGET = "budget";
static constexpr const char *ERR_INTERVAL_RANGE = "interval_range";
static constexpr const char *ERR_VALUE_RANGE = "value_range";
static constexpr const char *ERR_MASK_RANGE = "mask_range";
static constexpr const char *ERR_MS_RANGE = "ms_range";
static constexpr const char *ERR_MODE_RANGE = "mode_range";
static constexpr const char *ERR_NFC_SIZE = "nfc_size";
static constexpr const char *ERR_NFC_UNSUPPORTED = "nfc_unsupported";
static constexpr const char *ERR_TAP_UNSUPPORTED = "tap_unsupported";
static constexpr const char *ERR_BAD_CRC = "bad_crc";
static constexpr const char *ERR_CRC_MISMATCH = "crc_mismatch";
static constexpr const char *ERR_POOL_FULL = "pool_full";
static constexpr const char *ERR_OFFSET = "offset";
static constexpr const char *ERR_BAD_DATA = "bad_data";
static constexpr const char *ERR_FRAME_TIMEOUT = "frame_timeout";
static constexpr const char *ERR_IMAGE_DISABLED = "image_disabled";
static constexpr const char *ERR_FW_NONE = "fw_none";
static constexpr const char *ERR_FW_UNSUPPORTED = "fw_unsupported";
static constexpr const char *ERR_FW_BLOCKED = "fw_blocked";
static constexpr const char *ERR_FW_BUSY = "fw_busy";
static constexpr const char *ERR_FW_CURRENT = "fw_current";
static constexpr const char *ERRORS[] = {
    ERR_BAD_EUI, ERR_UNKNOWN_EUI, ERR_TABLE_FULL, ERR_BUDGET, ERR_INTERVAL_RANGE, ERR_VALUE_RANGE, ERR_MASK_RANGE,
    ERR_MS_RANGE, ERR_MODE_RANGE, ERR_NFC_SIZE, ERR_NFC_UNSUPPORTED, ERR_TAP_UNSUPPORTED, ERR_BAD_CRC,
    ERR_CRC_MISMATCH, ERR_POOL_FULL, ERR_OFFSET, ERR_BAD_DATA, ERR_FRAME_TIMEOUT, ERR_IMAGE_DISABLED, ERR_FW_NONE,
    ERR_FW_UNSUPPORTED, ERR_FW_BLOCKED, ERR_FW_BUSY, ERR_FW_CURRENT};
/// Actions (HA: esphome.<device>_bwry22_<name>) and their argument names, in registration order.
static constexpr const char *ACTIONS[][6] = {
    {"bwry22_adopt", "eui", nullptr},
    {"bwry22_remove", "eui", nullptr},
    {"bwry22_set_node", "eui", "interval", "image", "auto_update", nullptr},
    {"bwry22_led", "eui", "mask", "ms", nullptr},
    {"bwry22_set_nfc", "eui", "mode", "url", "state", "min_interval"},
    {"bwry22_set_tap", "eui", "enable", "feedback", nullptr},
    {"bwry22_put_frame", "eui", "crc", "offset", "data", nullptr},
    {"bwry22_fw_install", "eui", "force", nullptr},
    {"bwry22_pairing", "enable", nullptr},
    {"bwry22_sync", "nonce", nullptr},
};

// ---------------------------------------------------------------- helpers
/// "28dba7fffefc9366" (MSB first, ':' '-' allowed, any case) -> on-air little-endian bytes. False if malformed/zero.
inline bool parse_eui(const std::string &s, uint8_t le[8]) {
  uint8_t msb[8] = {0};
  int nd = 0;
  for (char c : s) {
    if (c == ':' || c == '-' || c == ' ')
      continue;
    const int v = bwry22_slots::hex_val(c);
    if (v < 0 || nd >= 16)
      return false;
    msb[nd / 2] = (uint8_t) ((msb[nd / 2] << 4) | v);
    nd++;
  }
  if (nd != 16)
    return false;
  for (int k = 0; k < 8; k++)
    le[k] = msb[7 - k];
  return !eui_zero(le);
}
inline std::string eui_str(const uint8_t *le) {
  char b[17];
  bwry22_slots::format_eui(b, le);
  return b;
}
inline std::string hex8(uint32_t v) {
  char b[9];
  snprintf(b, sizeof(b), "%08x", (unsigned) v);
  return b;
}
inline bool parse_hex32(const std::string &s, uint32_t *out) {
  if (s.size() != 8)
    return false;
  uint32_t v = 0;
  for (char c : s) {
    const int d = bwry22_slots::hex_val(c);
    if (d < 0)
      return false;
    v = (v << 4) | (uint32_t) d;
  }
  *out = v;
  return true;
}
/// Standard base64 (padding optional). Returns false on an invalid character / length.
inline bool base64_decode(const std::string &in, std::vector<uint8_t> &out) {
  out.clear();
  uint32_t acc = 0;
  int bits = 0, pad = 0;
  for (char c : in) {
    int v;
    if (c >= 'A' && c <= 'Z')
      v = c - 'A';
    else if (c >= 'a' && c <= 'z')
      v = c - 'a' + 26;
    else if (c >= '0' && c <= '9')
      v = c - '0' + 52;
    else if (c == '+')
      v = 62;
    else if (c == '/')
      v = 63;
    else if (c == '=') {
      pad++;
      continue;
    } else
      return false;
    if (pad)
      return false;  // data after padding
    acc = (acc << 6) | (uint32_t) v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back((uint8_t) (acc >> bits));
    }
  }
  return pad <= 2 && bits < 6 && !in.empty();
}
inline std::string i2s(long v) { return std::to_string(v); }

// ---------------------------------------------------------------- events + queue
struct KV {
  const char *key;
  std::string value;
};
struct Event {
  uint8_t type;
  uint32_t seq;
  std::vector<KV> kv;  // proto, seq, eui first, then the event's fields
};

/// Rough size of the event on the API (protobuf: tags + lengths + strings).
inline size_t encoded_size(const Event &e) {
  size_t n = 8 + strlen("esphome.bwry22_") + strlen(EV_NAMES[e.type]);
  for (const auto &kv : e.kv)
    n += 6 + strlen(kv.key) + kv.value.size();
  return n;
}

enum SinkState : uint8_t { SINK_READY = 0, SINK_WAIT, SINK_NO_CLIENT };
/// Where queued events go (ESPHome API in the adapter, fake clients in the host test).
class EventSink {
 public:
  /// READY: every connected client has room; WAIT: some client's buffer is full; NO_CLIENT: nobody to send to.
  virtual SinkState ready() = 0;
  /// Send; false = no subscriber took it (counted as dropped).
  virtual bool send(const Event &e) = 0;
};

class EventQueue {
 public:
  explicit EventQueue(size_t cap = 64) : cap_(cap < 4 ? 4 : cap) {}
  void set_capacity(size_t cap) { this->cap_ = cap < 4 ? 4 : cap; }
  /// Queue an event; seq is assigned here (+1 per event, also when it has to be dropped).
  uint32_t push(uint8_t type, const std::string &eui, std::vector<KV> fields) {
    Event e;
    e.type = type;
    e.seq = ++this->seq_;
    e.kv.reserve(fields.size() + 3);
    e.kv.push_back({"proto", i2s(PROTO)});
    e.kv.push_back({"seq", i2s((long) e.seq)});
    e.kv.push_back({"eui", eui});
    for (auto &f : fields)
      e.kv.push_back(std::move(f));
    if (this->q_.size() >= this->cap_) {
      bool made_room = false;
      for (auto it = this->q_.begin(); it != this->q_.end(); ++it) {
        if (evictable(it->type)) {
          this->q_.erase(it);
          this->dropped_++;
          made_room = true;
          break;
        }
      }
      if (!made_room) {
        if (evictable(type) || this->q_.size() >= 2 * this->cap_) {
          this->dropped_++;  // only critical events left: drop the new ordinary one
          return e.seq;
        }
        // critical event: allowed over the soft capacity (never displaced)
      }
    }
    this->q_.push_back(std::move(e));
    return this->seq_;
  }
  /// Send queued events while every client has room. Returns the number handed to the sink.
  int drain(EventSink &sink, int max = 16) {
    int n = 0;
    while (!this->q_.empty() && n < max) {
      const SinkState st = sink.ready();
      if (st == SINK_WAIT)
        break;  // wait for every client's buffer: nothing is lost
      if (st == SINK_NO_CLIENT || !sink.send(this->q_.front()))
        this->dropped_++;
      this->q_.pop_front();
      n++;
    }
    return n;
  }
  size_t size() const { return this->q_.size(); }
  size_t free() const { return this->q_.size() >= this->cap_ ? 0 : this->cap_ - this->q_.size(); }
  size_t capacity() const { return this->cap_; }
  uint32_t dropped() const { return this->dropped_; }
  uint32_t seq() const { return this->seq_; }
  const std::deque<Event> &items() const { return this->q_; }

 protected:
  size_t cap_;
  std::deque<Event> q_;
  uint32_t seq_{0};
  uint32_t dropped_{0};
};

// ---------------------------------------------------------------- frame buffer pool
enum PoolState : uint8_t { P_FREE = 0, P_RECEIVING, P_READY, P_OFFERED };
enum PutResult : uint8_t { PUT_PART = 0, PUT_COMPLETE, PUT_OFFSET, PUT_POOL_FULL, PUT_CRC_MISMATCH, PUT_TOO_LONG };

struct PoolSlot {
  PoolState state{P_FREE};
  int owner{-1};  // bridge table index
  uint32_t crc{0};
  uint32_t rx_len{0};
  uint32_t started_ms{0};
  uint32_t last_ms{0};
  uint8_t *buf{nullptr};
};

/// K buffers of FRAME_BYTES, allocated once (internal RAM: the radio ISR serves BLOCKs from them).
class FramePool {
 public:
  void init(int k, uint8_t *const *bufs) {
    this->k_ = k;
    for (int i = 0; i < k && i < MAX_K; i++)
      this->s_[i] = PoolSlot{P_FREE, -1, 0, 0, 0, 0, bufs[i]};
  }
  static constexpr int MAX_K = 8;
  int capacity() const { return this->k_; }
  int used() const {
    int n = 0;
    for (int i = 0; i < this->k_; i++)
      n += this->s_[i].state != P_FREE ? 1 : 0;
    return n;
  }
  int find(int owner) const {
    for (int i = 0; i < this->k_; i++)
      if (this->s_[i].state != P_FREE && this->s_[i].owner == owner)
        return i;
    return -1;
  }
  PoolSlot &slot(int i) { return this->s_[i]; }
  const PoolSlot &slot(int i) const { return this->s_[i]; }

  /// Chunk of a frame for `owner`. offset 0 starts a new frame (replaces the owner's frame in the same buffer; the
  /// caller withdraws it from the radio first - *replaced = true). *slot_out = buffer index.
  PutResult put(int owner, uint32_t crc, uint32_t offset, const uint8_t *data, size_t len, uint32_t now_ms,
                int *slot_out, bool *replaced) {
    *replaced = false;
    int i = this->find(owner);
    if (offset == 0) {
      if (i >= 0) {
        *replaced = this->s_[i].state == P_READY || this->s_[i].state == P_OFFERED;
      } else {
        for (int j = 0; j < this->k_ && i < 0; j++)
          if (this->s_[j].state == P_FREE)
            i = j;
        if (i < 0)
          return PUT_POOL_FULL;
      }
      PoolSlot &s = this->s_[i];
      s.state = P_RECEIVING;
      s.owner = owner;
      s.crc = crc;
      s.rx_len = 0;
      s.started_ms = now_ms;
    } else if (i < 0 || this->s_[i].state != P_RECEIVING || this->s_[i].rx_len != offset || this->s_[i].crc != crc) {
      return PUT_OFFSET;
    }
    PoolSlot &s = this->s_[i];
    *slot_out = i;
    if (offset + len > FRAME_BYTES) {
      this->free_slot(i);
      return PUT_TOO_LONG;
    }
    memcpy(s.buf + offset, data, len);
    s.rx_len = (uint32_t) (offset + len);
    s.last_ms = now_ms;
    if (s.rx_len < FRAME_BYTES)
      return PUT_PART;
    if (bwry22_image::crc32_ieee(s.buf, FRAME_BYTES) != s.crc) {
      this->free_slot(i);
      return PUT_CRC_MISMATCH;
    }
    s.state = P_READY;
    return PUT_COMPLETE;
  }
  /// RECEIVING frames without a chunk for FRAME_TIMEOUT_MS: freed, owners returned.
  std::vector<int> expire(uint32_t now_ms) {
    std::vector<int> owners;
    for (int i = 0; i < this->k_; i++) {
      PoolSlot &s = this->s_[i];
      if (s.state == P_RECEIVING && now_ms - s.last_ms >= FRAME_TIMEOUT_MS) {
        owners.push_back(s.owner);
        this->free_slot(i);
      }
    }
    return owners;
  }
  void free_slot(int i) {
    uint8_t *b = this->s_[i].buf;
    this->s_[i] = PoolSlot{};
    this->s_[i].buf = b;
  }
  /// Owner's frame freed (removed / images off / shown). Returns true if it held one.
  bool release(int owner) {
    const int i = this->find(owner);
    if (i < 0)
      return false;
    this->free_slot(i);
    return true;
  }

 protected:
  int k_{0};
  PoolSlot s_[MAX_K];
};

// ---------------------------------------------------------------- radio side of the bridge front
/// Radio core calls (Bwry22Controller in the adapter, a recorder in the host test).
class RadioPort {
 public:
  virtual void assign(int idx, const uint8_t *eui, bool image_enabled) = 0;
  virtual void release(int idx) = 0;
  virtual void set_interval(int idx, uint16_t s) = 0;
  /// Scheduler hint only (interval the node reported before, not sent to it).
  virtual void set_hint(int idx, uint16_t s) = 0;
  virtual void queue_led(int idx, uint8_t mask, uint16_t ms) = 0;
  virtual void publish_image(int idx, const uint8_t *buf, uint32_t crc, uint16_t len) = 0;
  virtual void set_image_enabled(int idx, bool en) = 0;
  virtual void publish_nfc(int idx, uint8_t *buf, const uint8_t *img, uint32_t crc) = 0;
  virtual void set_tap_config(int idx, uint8_t cfg, bool feedback) = 0;
  virtual void set_fw_wanted(int idx, bool on) = 0;
  virtual bool has_fw() const = 0;
  virtual uint16_t fw_version() const = 0;
  /// Enough heap for one more entry / NFC buffer (budget check).
  virtual bool heap_ok() const = 0;
};

/// Per-entry runtime (RAM only): the shared core + pending NFC record buffer (heap, only while pending).
struct NodeRt {
  bwry22_core::NodeCore core;
  // last readings (contract `checkin` / `node` fields)
  uint32_t nfc_crc{0};
  uint16_t vbat_mv{0};
  int16_t temp_cc{0x7FFF};
  uint16_t interval{0};
  int8_t rssi{0};
  uint8_t lqi{0};
  uint8_t nfc_caps{0};
  uint8_t tap_count{0};
  uint8_t *nfc_buf{nullptr};
  uint32_t nfc_published{0};
  uint8_t img_state{0};  // contract `img`: 0 none, 1 waiting on the controller, 2 offered, 3 on the screen
  uint8_t led_mask{0};   // pending LED command (0 = none)
};

/// Everything of the bridge front except ESPHome: table, runtime, pool, queue, handlers.
template<int CAP> class Bridge {
 public:
  Table<CAP> table;
  NodeRt rt[CAP];
  FramePool pool;
  EventQueue events{64};
  bwry22_slots::DiscoveredList discovered;

  void set_radio(RadioPort *r) { this->radio_ = r; }
  void set_nfc_state_format(uint8_t f) { this->nfc_fmt_ = f; }
  void set_pairing_timeout_ms(uint32_t ms) { this->pairing_timeout_ms_ = ms; }
  bool pairing() const { return this->pairing_; }
  bool table_full() const { return this->table_full_flag_; }
  int nfc_buffers() const { return this->nfc_bufs_; }

  /// After the table was loaded/imported: hand every entry to the radio core.
  void start() {
    for (int i = 0; i < this->table.max_nodes(); i++) {
      this->rt[i] = NodeRt();
      if (!this->table.used(i))
        continue;
      this->activate_(i);
    }
    this->table_full_flag_ = this->table.full();
  }

  // ---- actions (contract proto 1). Every handler answers with exactly one event (confirmation or error).
  void adopt(const std::string &eui_s) {
    uint8_t eui[8];
    if (!parse_eui(eui_s, eui))
      return this->error_("adopt", eui_s, ERR_BAD_EUI);
    int idx = this->table.find(eui);
    if (idx < 0 && !this->radio_->heap_ok())
      return this->error_("adopt", eui_str(eui), ERR_BUDGET);
    const AddResult r = this->table.add(eui, 0, &idx);
    if (r == ADD_FULL) {
      this->table_full_flag_ = true;
      return this->error_("adopt", eui_str(eui), ERR_TABLE_FULL);
    }
    if (r == ADD_OK) {
      this->rt[idx] = NodeRt();
      this->activate_(idx);
      this->discovered.remove(eui);
      this->flush_now_ = true;
    }
    this->table_full_flag_ = this->table.full();
    this->events.push(EV_ADOPTED, eui_str(eui),
                      {{"gen", i2s(this->table.generation())}, {"new", r == ADD_OK ? "1" : "0"},
                       {"origin_slot", i2s(this->table.at(idx).origin_slot)}});
  }

  void remove(const std::string &eui_s) {
    uint8_t eui[8];
    if (!parse_eui(eui_s, eui))
      return this->error_("remove", eui_s, ERR_BAD_EUI);
    const int idx = this->table.find(eui);
    if (idx < 0)
      return this->error_("remove", eui_str(eui), ERR_UNKNOWN_EUI);
    this->deactivate_(idx);
    uint8_t origin = 0;
    this->table.remove(eui, &origin);
    this->flush_now_ = true;
    this->table_full_flag_ = this->table.full();
    this->events.push(EV_REMOVED, eui_str(eui), {{"gen", i2s(this->table.generation())}, {"origin_slot", i2s(origin)}});
  }

  void set_node(const std::string &eui_s, int32_t interval, int32_t image, int32_t auto_update) {
    int idx;
    if (!this->lookup_("set_node", eui_s, &idx))
      return;
    if (interval != 0 && (interval < INTERVAL_MIN || interval > INTERVAL_MAX))
      return this->error_("set_node", eui_s, ERR_INTERVAL_RANGE, idx);
    if (!flag_ok_(image, true) || !flag_ok_(auto_update, true))
      return this->error_("set_node", eui_s, ERR_VALUE_RANGE, idx);
    Record &r = this->table.at(idx);
    bool changed = false;
    if (interval != 0 && r.interval != interval) {
      r.interval = (uint16_t) interval;
      this->radio_->set_interval(idx, r.interval);
      changed = true;
    }
    if (image >= 0 && ((r.flags & F_IMAGE) != 0) != (image == 1)) {
      r.flags = image ? (r.flags | F_IMAGE) : (r.flags & ~F_IMAGE);
      this->radio_->set_image_enabled(idx, image == 1);
      if (!image)
        this->drop_frame_(idx);
      changed = true;
    }
    if (auto_update >= 0 && ((r.flags & F_AUTO_UPDATE) != 0) != (auto_update == 1)) {
      r.flags = auto_update ? (r.flags | F_AUTO_UPDATE) : (r.flags & ~F_AUTO_UPDATE);
      this->rt[idx].core.fw.auto_update = auto_update == 1;
      changed = true;
    }
    if (changed)
      this->table.mark_dirty(idx);
    this->events.push(EV_UPDATED, this->eui_(idx),
                      {{"gen", i2s(this->table.generation())}, {"changed", changed ? "1" : "0"}, {"cmd", "set_node"}});
  }

  void led(const std::string &eui_s, int32_t mask, int32_t ms) {
    int idx;
    if (!this->lookup_("led", eui_s, &idx))
      return;
    if (mask < 0 || mask > 15)
      return this->error_("led", eui_s, ERR_MASK_RANGE, idx);
    if (ms < 0 || ms > LED_MS_MAX || (ms == 0 && mask != 0))
      return this->error_("led", eui_s, ERR_MS_RANGE, idx);
    this->radio_->queue_led(idx, (uint8_t) mask, (uint16_t) ms);
    this->rt[idx].led_mask = (uint8_t) mask;
    this->events.push(EV_QUEUED, this->eui_(idx), {{"cmd", "led"}});
  }

  void set_nfc(const std::string &eui_s, int32_t mode, const std::string &url, const std::string &state,
               int32_t min_interval, uint32_t now_ms) {
    int idx;
    if (!this->lookup_("set_nfc", eui_s, &idx))
      return;
    if (mode < 0 || mode > 3)
      return this->error_("set_nfc", eui_s, ERR_MODE_RANGE, idx);
    if (min_interval != 0 && (min_interval < (int32_t) bwry22_nfc::MIN_INTERVAL_MIN_S ||
                              min_interval > (int32_t) bwry22_nfc::MIN_INTERVAL_MAX_S))
      return this->error_("set_nfc", eui_s, ERR_INTERVAL_RANGE, idx);
    Record &r = this->table.at(idx);
    NodeRt &n = this->rt[idx];
    if (mode != 0 && !this->nfc_capable_(idx))
      return this->error_("set_nfc", eui_s, ERR_NFC_UNSUPPORTED, idx);
    uint8_t img[bwry22_nfc::IMG_LEN];
    uint32_t crc = 0;
    if (mode != 0) {
      static const bwry22_nfc::Mode MAP[4] = {bwry22_nfc::MODE_KEEP, bwry22_nfc::MODE_HA_TAG,
                                              bwry22_nfc::MODE_HA_TAG_STATE, bwry22_nfc::MODE_CUSTOM_URL};
      const std::string es = this->eui_(idx);
      const auto b = bwry22_nfc::build(MAP[mode], es.c_str(), url, state, (bwry22_nfc::StateFormat) this->nfc_fmt_, img);
      if (b.err != bwry22_nfc::BUILD_OK)
        return this->error_("set_nfc", eui_s, ERR_NFC_SIZE, idx);
      crc = bwry22_nfc::crc32(img, bwry22_nfc::IMG_LEN);
      if (n.nfc_buf == nullptr) {
        if (this->nfc_bufs_ >= NFC_BUFFERS_MAX || !this->radio_->heap_ok())
          return this->error_("set_nfc", eui_s, ERR_BUDGET, idx);
        n.nfc_buf = static_cast<uint8_t *>(malloc(bwry22_nfc::IMG_LEN));
        if (n.nfc_buf == nullptr)
          return this->error_("set_nfc", eui_s, ERR_BUDGET, idx);
        this->nfc_bufs_++;
      } else if (n.nfc_published) {
        this->radio_->publish_nfc(idx, nullptr, nullptr, 0);  // withdraw before the buffer changes
        n.nfc_published = 0;
      }
      memcpy(n.nfc_buf, img, bwry22_nfc::IMG_LEN);
    } else {
      this->drop_nfc_(idx);
    }
    n.core.nfc.set_min_interval_s(min_interval ? (uint32_t) min_interval : bwry22_nfc::MIN_INTERVAL_DEFAULT_S);
    n.core.nfc.set_wanted(crc, now_ms);
    r.nfc_crc = crc;
    r.nfc_mode = (uint8_t) mode;
    r.nfc_min_interval = (uint16_t) (min_interval > 65535 ? 65535 : min_interval);
    this->table.mark_dirty(idx);
    this->nfc_service_(idx, now_ms);
    this->events.push(EV_QUEUED, this->eui_(idx), {{"cmd", "set_nfc"}});
  }

  void set_tap(const std::string &eui_s, int32_t enable, int32_t feedback) {
    int idx;
    if (!this->lookup_("set_tap", eui_s, &idx))
      return;
    if (!flag_ok_(enable, true) || !flag_ok_(feedback, true))
      return this->error_("set_tap", eui_s, ERR_VALUE_RANGE, idx);
    Record &r = this->table.at(idx);
    if (enable == 1 && r.fw != 0 && r.fw < bwry22_tap::FW_TAP_MIN)
      return this->error_("set_tap", eui_s, ERR_TAP_UNSUPPORTED, idx);
    const uint8_t before = r.flags;
    if (enable >= 0)
      r.flags = enable ? (r.flags | F_TAP) : (r.flags & ~F_TAP);
    if (feedback >= 0)
      r.flags = feedback ? (r.flags | F_TAP_FEEDBACK) : (r.flags & ~F_TAP_FEEDBACK);
    const bool changed = r.flags != before;
    if (changed) {
      this->table.mark_dirty(idx);
      this->push_tap_(idx);
    }
    this->events.push(EV_UPDATED, this->eui_(idx),
                      {{"gen", i2s(this->table.generation())}, {"changed", changed ? "1" : "0"}, {"cmd", "set_tap"}});
  }

  void put_frame(const std::string &eui_s, const std::string &crc_s, int32_t offset, const std::string &data,
                 uint32_t now_ms) {
    int idx;
    if (!this->lookup_("put_frame", eui_s, &idx))
      return;
    if (!(this->table.at(idx).flags & F_IMAGE))
      return this->error_("put_frame", eui_s, ERR_IMAGE_DISABLED, idx);
    uint32_t crc;
    if (!parse_hex32(crc_s, &crc))
      return this->error_("put_frame", eui_s, ERR_BAD_CRC, idx);
    if (offset < 0 || offset >= (int32_t) FRAME_BYTES)
      return this->error_("put_frame", eui_s, ERR_OFFSET, idx);
    std::vector<uint8_t> bytes;
    if (!base64_decode(data, bytes))
      return this->error_("put_frame", eui_s, ERR_BAD_DATA, idx);
    if (offset == 0) {
      const int cur = this->pool.find(idx);
      if (cur >= 0 && this->pool.slot(cur).state != P_RECEIVING) {
        this->radio_->publish_image(idx, nullptr, 0, 0);  // withdraw before the buffer is overwritten
        this->rt[idx].img_state = 0;
      }
    }
    int slot = -1;
    bool replaced = false;
    const PutResult pr = this->pool.put(idx, crc, (uint32_t) offset, bytes.data(), bytes.size(), now_ms, &slot, &replaced);
    switch (pr) {
      case PUT_PART:
        return;  // no event per chunk; the last one answers with `frame`
      case PUT_OFFSET:
        return this->error_("put_frame", eui_s, ERR_OFFSET, idx);
      case PUT_POOL_FULL:
        return this->error_("put_frame", eui_s, ERR_POOL_FULL, idx);
      case PUT_TOO_LONG:
        return this->error_("put_frame", eui_s, ERR_BAD_DATA, idx);
      case PUT_CRC_MISMATCH:
        return this->error_("put_frame", eui_s, ERR_CRC_MISMATCH, idx);
      case PUT_COMPLETE:
        break;
    }
    const PoolSlot &s = this->pool.slot(slot);
    this->radio_->publish_image(idx, s.buf, crc, (uint16_t) FRAME_BYTES);
    this->rt[idx].img_state = 1;
    this->events.push(EV_FRAME, this->eui_(idx), {{"crc", hex8(crc)}, {"ms", i2s((long) (now_ms - s.started_ms))}});
  }

  void fw_install(const std::string &eui_s, int32_t force, uint32_t now_ms) {
    int idx;
    if (!this->lookup_("fw_install", eui_s, &idx))
      return;
    if (!flag_ok_(force, false))
      return this->error_("fw_install", eui_s, ERR_VALUE_RANGE, idx);
    if (!this->radio_->has_fw())
      return this->error_("fw_install", eui_s, ERR_FW_NONE, idx);
    NodeRt &n = this->rt[idx];
    const uint16_t latest = this->radio_->fw_version();
    if (!force && n.core.fw.failed_version == latest && latest != 0)
      return this->error_("fw_install", eui_s, ERR_FW_BLOCKED, idx);
    if (!force && (n.core.fw.requested || n.core.fw.reboot_wait))
      return this->error_("fw_install", eui_s, ERR_FW_BUSY, idx);
    FwPort port(this, idx);
    const std::string es = this->eui_(idx);
    const auto r = n.core.fw.install(port, es.c_str(), force == 1, n.core.seen, true, latest, now_ms);
    if (r == bwry22_core::INSTALL_UNSUPPORTED)
      return this->error_("fw_install", eui_s, ERR_FW_UNSUPPORTED, idx);
    if (r == bwry22_core::INSTALL_CURRENT)
      return this->error_("fw_install", eui_s, ERR_FW_CURRENT, idx);
    if (r != bwry22_core::INSTALL_OK)
      return this->error_("fw_install", eui_s, ERR_FW_NONE, idx);
    this->events.push(EV_QUEUED, es, {{"cmd", "fw_install"}});
  }

  void set_pairing(int32_t enable, uint32_t now_ms) {
    if (enable != 0 && enable != 1)
      return this->error_("pairing", "", ERR_VALUE_RANGE);
    this->pairing_ = enable == 1;
    this->pairing_until_ms_ = now_ms + this->pairing_timeout_ms_;
    this->events.push(EV_PAIRING, "", {{"enable", enable ? "1" : "0"}});
  }

  void sync(int32_t nonce) {
    this->sync_active_ = true;
    this->sync_cursor_ = 0;
    this->sync_count_ = 0;
    this->sync_nonce_ = nonce;
  }

  // ---- radio events from the core (main loop)
  void on_radio(const RadioEvent &e, uint32_t now_ms) {
    const int idx = e.node_idx;
    if (idx < 0 || !this->table.used(idx))
      return;
    NodeRt &n = this->rt[idx];
    Record &r = this->table.at(idx);
    const std::string es = this->eui_(idx);
    using namespace esphome::bwry22;
    if (e.type == EVT_CHECKIN) {
      const bool first = n.core.on_checkin(now_ms, e.crc);
      n.vbat_mv = e.vbat_mv;
      n.temp_cc = e.temp_cc;
      n.rssi = e.rssi;
      n.lqi = e.lqi;
      n.interval = e.interval_s;
      if (e.nfc_tail) {
        n.nfc_caps = e.nfc_caps;
        n.nfc_crc = e.ndef_crc;
        n.tap_count = e.tap_count;
      }
      FwPort port(this, idx);
      const bool had_req = n.core.fw.requested, had_reboot = n.core.fw.reboot_wait;
      const uint8_t kind_before = n.core.fw.fail_kind;
      n.core.fw.on_checkin(port, es.c_str(), e.fw, e.ota, e.bl_ver, first, this->radio_->has_fw(),
                           this->radio_->fw_version(), now_ms);
      const uint16_t latest = this->radio_->fw_version();
      if ((had_req || had_reboot) && !n.core.fw.requested && n.core.fw.installed == latest && latest != 0)
        this->ota_event_(idx, "installed", 100);
      if (kind_before != bwry22_core::FAIL_ROLLBACK && n.core.fw.fail_kind == bwry22_core::FAIL_ROLLBACK)
        this->ota_event_(idx, "rollback", 0);
      if (e.action == ACT_FIRMWARE && e.status == ST_OK)
        this->ota_event_(idx, "offered", 0);
      if (e.interval_s != 0 && r.seen_interval != e.interval_s) {
        r.seen_interval = e.interval_s;
        this->table.mark_dirty(idx);
      }
      // frame: offered / shown (buffer freed once the screen shows it)
      const int ps = this->pool.find(idx);
      if (ps >= 0) {
        PoolSlot &s = this->pool.slot(ps);
        if ((s.state == P_READY || s.state == P_OFFERED) && e.crc == s.crc) {
          this->radio_->publish_image(idx, nullptr, 0, 0);
          this->pool.free_slot(ps);
          n.img_state = 3;
        } else if (s.state == P_READY && e.action == ACT_IMAGE && e.status == ST_OK) {
          s.state = P_OFFERED;
          n.img_state = 2;
        }
      }
      if (e.led_cleared)
        n.led_mask = 0;
      // taps
      if (r.flags & F_TAP) {
        const uint8_t ev = n.core.tap.on_checkin(e.nfc_tail, e.fw, e.nfc_caps, e.nfc_state, e.flags, e.tap_count);
        if (ev & bwry22_tap::EV_TAP_LATE)
          this->events.push(EV_TAP, es, {{"kind", "tap_late"}, {"count", i2s(e.tap_count)}});
        if (ev & bwry22_tap::EV_TAP)
          this->events.push(EV_TAP, es, {{"kind", "tap"}, {"count", i2s(e.tap_count)}});
      } else {
        n.core.tap.on_checkin(e.nfc_tail, e.fw, e.nfc_caps, e.nfc_state, e.flags, e.tap_count);
      }
      // NFC
      n.core.nfc.on_checkin(e.nfc_tail, e.fw, e.nfc_caps, e.ndef_crc);
      if (n.nfc_buf != nullptr && n.core.nfc.up_to_date())
        this->drop_nfc_(idx);  // written: buffer freed
      this->nfc_service_(idx, now_ms);
      this->events.push(EV_CHECKIN, es, this->node_fields_(idx, false, now_ms));
    } else if (e.type == EVT_DONE) {
      this->events.push(EV_DONE, es, {{"crc", hex8(e.crc)}, {"result", i2s(e.result)}});
    } else if (e.type == EVT_NFC_DONE) {
      n.core.nfc.on_done(e.result, e.nfc_blocks, now_ms, e.nfc_detail);
      if (e.result == bwry22_nfc::RES_OK || e.result == bwry22_nfc::RES_UNCHANGED)
        this->drop_nfc_(idx);
      this->nfc_service_(idx, now_ms);
      this->events.push(EV_NFC_DONE, es,
                        {{"crc", hex8(e.crc)}, {"result", i2s(e.result)}, {"blocks", i2s(e.nfc_blocks)},
                         {"detail", i2s(e.nfc_detail)}});
    } else if (e.type == EVT_FW_BLOCK) {
      if (e.status == ST_OK && e.n != 0) {
        const int before = (int) (n.core.fw.progress / 10);
        n.core.fw.on_block(e.fw_offset, e.n, e.fw_len);
        if ((int) (n.core.fw.progress / 10) != before)
          this->ota_event_(idx, "progress", (int) n.core.fw.progress);
      }
    } else if (e.type == EVT_FW_DONE) {
      FwPort port(this, idx);
      n.core.fw.on_done(port, es.c_str(), e.result, e.fw_slot, this->radio_->fw_version(), now_ms);
      this->ota_event_(idx, e.result == bwry22_core::FWR_OK ? "done" : "failed", (int) n.core.fw.progress);
    }
  }

  /// Check-in of an EUI that is not in the table: `discovered` (pairing mode only, once per EUI per 60 s).
  void on_unknown_checkin(const RadioEvent &e, uint32_t now_ms) {
    if (!this->pairing_)
      return;
    this->discovered.add(e.eui, e.fw, e.rssi, e.ota, now_ms);
    int k = -1;
    for (int i = 0; i < (int) this->disc_seen_.size(); i++)
      if (memcmp(this->disc_seen_[i].eui, e.eui, 8) == 0)
        k = i;
    if (k >= 0 && now_ms - this->disc_seen_[k].ms < DISCOVERED_REPEAT_MS)
      return;
    if (k < 0) {
      if (this->disc_seen_.size() >= 16)
        this->disc_seen_.erase(this->disc_seen_.begin());
      this->disc_seen_.push_back(Seen{});
      k = (int) this->disc_seen_.size() - 1;
      memcpy(this->disc_seen_[k].eui, e.eui, 8);
    }
    this->disc_seen_[k].ms = now_ms;
    this->events.push(EV_DISCOVERED, eui_str(e.eui), {{"fw", i2s(e.fw)}, {"rssi", i2s(e.rssi)}});
  }

  /// Main loop: frame timeouts, NFC offers, pairing timeout, sync series.
  void loop(uint32_t now_ms) {
    for (int owner : this->pool.expire(now_ms))
      this->error_("put_frame", this->eui_(owner), ERR_FRAME_TIMEOUT);
    for (int i = 0; i < this->table.max_nodes(); i++)
      if (this->rt[i].nfc_buf != nullptr)
        this->nfc_service_(i, now_ms);
    if (this->pairing_ && (int32_t) (now_ms - this->pairing_until_ms_) >= 0) {
      this->pairing_ = false;
      this->events.push(EV_PAIRING, "", {{"enable", "0"}});
    }
    this->sync_step_(now_ms);
  }
  bool sync_active() const { return this->sync_active_; }
  bool take_flush_now() {
    const bool f = this->flush_now_;
    this->flush_now_ = false;
    return f;
  }
  bool tap_listen_wanted(int idx) const {
    if (!this->table.used(idx) || !(this->table.at(idx).flags & F_TAP))
      return false;
    return this->rt[idx].core.tap.listen_wanted(true, this->table.at(idx).fw);
  }

  /// `node` / `checkin` fields of an entry.
  std::vector<KV> node_fields_(int idx, bool full, uint32_t now_ms) const {
    const NodeRt &n = this->rt[idx];
    const Record &r = this->table.at(idx);
    const auto &c = n.core;
    char t[16];
    if (!c.seen || n.temp_cc == 0x7FFF)
      t[0] = 0;
    else
      snprintf(t, sizeof(t), "%.2f", n.temp_cc / 100.0);
    std::vector<KV> f = {{"batt_mv", i2s(n.vbat_mv)},
                         {"temp_c", t},
                         {"rssi", i2s(n.rssi)},
                         {"lqi", i2s(n.lqi)},
                         {"crc", hex8(c.displayed_crc)},
                         {"fw", i2s(c.seen ? c.fw.installed : r.fw)},
                         {"ota", i2s(c.seen ? c.fw.ota : r.ota)},
                         {"interval", i2s(c.seen ? n.interval : (r.interval ? r.interval : r.seen_interval))},
                         {"nfc_caps", i2s(n.nfc_caps)},
                         {"nfc_crc", hex8(n.nfc_crc)},
                         {"tap_count", i2s(n.tap_count)},
                         {"img", i2s(n.img_state)}};
    if (full) {
      const int ps = this->pool.find(idx);
      const uint8_t pending = (ps >= 0 ? 1 : 0) | (n.led_mask ? 2 : 0) | (n.nfc_buf ? 4 : 0) |
                              ((c.fw.requested || c.fw.reboot_wait) ? 8 : 0);
      f.push_back({"last_seen_s", c.seen ? i2s((long) ((now_ms - c.last_seen_ms) / 1000)) : "-1"});
      f.push_back({"flags", i2s(r.flags)});
      f.push_back({"origin_slot", i2s(r.origin_slot)});
      f.push_back({"pending", i2s(pending)});
    }
    return f;
  }

 protected:
  /// FwSink of one entry.
  struct FwPort : bwry22_core::FwSink {
    FwPort(Bridge *b, int i) : b(b), idx(i) {}
    void fw_wanted(bool on) override { b->radio_->set_fw_wanted(idx, on); }
    void fw_store() override {
      Record &r = b->table.at(idx);
      const auto &f = b->rt[idx].core.fw;
      if (r.fw != f.installed || r.ota != f.ota || r.fw_failed != f.failed_version || r.fail_kind != f.fail_kind) {
        r.fw = f.installed;
        r.ota = f.ota;
        r.fw_failed = f.failed_version;
        r.fail_kind = f.fail_kind;
        b->table.mark_dirty(idx);
      }
    }
    Bridge *b;
    int idx;
  };

  static bool flag_ok_(int32_t v, bool allow_keep) { return v == 0 || v == 1 || (allow_keep && v == -1); }
  std::string eui_(int idx) const { return eui_str(this->table.at(idx).eui); }
  bool lookup_(const char *cmd, const std::string &eui_s, int *idx) {
    uint8_t eui[8];
    if (!parse_eui(eui_s, eui)) {
      this->error_(cmd, eui_s, ERR_BAD_EUI);
      return false;
    }
    *idx = this->table.find(eui);
    if (*idx < 0) {
      this->error_(cmd, eui_str(eui), ERR_UNKNOWN_EUI);
      return false;
    }
    return true;
  }
  void error_(const char *cmd, const std::string &eui, const char *reason, int idx = -1) {
    std::string e = idx >= 0 ? this->eui_(idx) : eui;
    uint8_t tmp[8];
    if (idx < 0 && parse_eui(eui, tmp))
      e = eui_str(tmp);
    else if (idx < 0)
      e = eui.substr(0, 32);
    this->events.push(EV_ERROR, e, {{"cmd", cmd}, {"reason", reason}});
  }
  void ota_event_(int idx, const char *state, int pct) {
    this->events.push(EV_OTA, this->eui_(idx),
                      {{"state", state}, {"pct", i2s(pct)}, {"version", i2s(this->radio_->fw_version())}});
  }
  bool nfc_capable_(int idx) const {
    const NodeRt &n = this->rt[idx];
    const Record &r = this->table.at(idx);
    if (n.core.seen)
      return n.core.nfc.supported();
    return r.fw == 0 || r.fw >= bwry22_core::FW_NFC_MIN;  // unknown yet: accepted, offered once supported
  }
  void activate_(int idx) {
    Record &r = this->table.at(idx);
    NodeRt &n = this->rt[idx];
    this->radio_->assign(idx, r.eui, (r.flags & F_IMAGE) != 0);
    n.core.fw.restore(r.fw, r.ota, r.fw_failed, r.fail_kind);
    n.core.fw.auto_update = (r.flags & F_AUTO_UPDATE) != 0;
    n.core.nfc.set_min_interval_s(r.nfc_min_interval ? r.nfc_min_interval : bwry22_nfc::MIN_INTERVAL_DEFAULT_S);
    if (r.interval)
      this->radio_->set_interval(idx, r.interval);
    else
      this->radio_->set_hint(idx, r.seen_interval);  // hunt cycle after a restart (node's own interval)
    this->push_tap_(idx);
  }
  void deactivate_(int idx) {
    this->drop_frame_(idx);
    this->drop_nfc_(idx);
    this->radio_->release(idx);
    this->rt[idx] = NodeRt();
  }
  void push_tap_(int idx) {
    const Record &r = this->table.at(idx);
    const bool on = (r.flags & F_TAP) != 0;
    this->radio_->set_tap_config(idx, bwry22_tap::rsp_config(on), on && (r.flags & F_TAP_FEEDBACK));
  }
  void drop_frame_(int idx) {
    if (this->pool.find(idx) >= 0) {
      this->radio_->publish_image(idx, nullptr, 0, 0);
      this->pool.release(idx);
    }
    this->rt[idx].img_state = 0;
  }
  void drop_nfc_(int idx) {
    NodeRt &n = this->rt[idx];
    if (n.nfc_published)
      this->radio_->publish_nfc(idx, nullptr, nullptr, 0);
    n.nfc_published = 0;
    if (n.nfc_buf != nullptr) {
      free(n.nfc_buf);
      n.nfc_buf = nullptr;
      this->nfc_bufs_--;
    }
  }
  /// Offer / withdraw the NFC record for the radio (shared write policy: stability, min interval, retries).
  void nfc_service_(int idx, uint32_t now_ms) {
    NodeRt &n = this->rt[idx];
    const uint32_t want = n.nfc_buf != nullptr ? n.core.nfc.offer_crc(now_ms) : 0;
    if (want == n.nfc_published)
      return;
    this->radio_->publish_nfc(idx, n.nfc_buf, want ? n.nfc_buf : nullptr, want);
    n.nfc_published = want;
  }
  void sync_step_(uint32_t now_ms) {
    if (!this->sync_active_)
      return;
    while (this->events.free() >= 4 && this->sync_cursor_ < this->table.max_nodes()) {
      const int i = this->sync_cursor_++;
      if (!this->table.used(i))
        continue;
      this->events.push(EV_NODE, this->eui_(i), this->node_fields_(i, true, now_ms));
      this->sync_count_++;
    }
    if (this->sync_cursor_ < this->table.max_nodes() || this->events.free() < 1)
      return;
    std::string caps = "nfc,tap";
    if (this->radio_->has_fw())
      caps += ",fw";
    this->events.push(EV_SYNC_DONE, "",
                      {{"nonce", i2s(this->sync_nonce_)},
                       {"gen", i2s(this->table.generation())},
                       {"count", i2s(this->sync_count_)},
                       {"max_nodes", i2s(this->table.max_nodes())},
                       {"buffers", i2s(this->pool.capacity())},
                       {"buffers_used", i2s(this->pool.used())},
                       {"dropped", i2s(this->events.dropped())},
                       {"caps", caps},
                       {"fw_release", i2s(this->radio_->has_fw() ? this->radio_->fw_version() : 0)},
                       {"table_full", this->table_full_flag_ ? "1" : "0"}});
    this->sync_active_ = false;
  }

  RadioPort *radio_{nullptr};
  uint8_t nfc_fmt_{bwry22_nfc::STATE_QUERY};
  int nfc_bufs_{0};
  bool pairing_{false};
  uint32_t pairing_until_ms_{0};
  uint32_t pairing_timeout_ms_{300000};
  bool table_full_flag_{false};
  bool flush_now_{false};
  bool sync_active_{false};
  int sync_cursor_{0};
  int sync_count_{0};
  int32_t sync_nonce_{0};
  struct Seen {
    uint8_t eui[8];
    uint32_t ms;
  };
  std::vector<Seen> disc_seen_;
};

// ---------------------------------------------------------------- bench_sim (bench YAML only, task 5.7)
/// Virtual display check-ins for the bench (channel 15 / PAN 0x5350 only): injected into the bridge front exactly
/// like radio check-ins. EUIs fdfeb55e0000xxxx.
class SimGen {
 public:
  void init(int n, uint16_t interval_s, uint16_t tap_permille, uint32_t now_ms) {
    this->n_ = n;
    this->interval_ms_ = (uint32_t) interval_s * 1000u;
    this->tap_permille_ = tap_permille;
    this->next_.assign(n, 0);
    this->seq_.assign(n, 0);
    this->taps_.assign(n, 0);
    for (int i = 0; i < n; i++)  // spread over the interval
      this->next_[i] = now_ms + (uint32_t) ((uint64_t) this->interval_ms_ * i / (n ? n : 1));
  }
  int count() const { return this->n_; }
  static void eui(int i, uint8_t out[8]) {
    const uint8_t le[8] = {(uint8_t) (i & 0xFF), (uint8_t) (i >> 8), 0x00, 0x00, 0x5E, 0xB5, 0xFE, 0xFD};
    memcpy(out, le, 8);
  }
  /// Due check-ins at now_ms (at most max). node_idx is filled in by the caller.
  int tick(uint32_t now_ms, RadioEvent *out, int max) {
    int k = 0;
    for (int i = 0; i < this->n_ && k < max; i++) {
      if ((int32_t) (now_ms - this->next_[i]) < 0)
        continue;
      this->next_[i] += this->interval_ms_;
      RadioEvent &e = out[k++];
      memset(&e, 0, sizeof(e));
      e.type = esphome::bwry22::EVT_CHECKIN;
      e.node_idx = -1;
      eui(i, e.eui);
      e.seq = ++this->seq_[i];
      e.vbat_mv = 2900;
      e.temp_cc = 2150;
      e.crc = 0;
      e.fw = 0x0008;
      e.ota = bwry22_core::OTA_CAPABLE;
      e.bl_ver = 1;
      e.interval_s = (uint16_t) (this->interval_ms_ / 1000u);
      e.rssi = -60;
      e.lqi = 200;
      e.status = esphome::bwry22::ST_OK;
      e.lat_us = -1;
      e.nfc_tail = true;
      e.nfc_caps = 0x0F;
      e.ndef_crc = 0x12345678;
      this->rng_ = this->rng_ * 1103515245u + 12345u;
      if ((this->rng_ >> 16) % 1000 < this->tap_permille_) {
        this->taps_[i]++;
        e.flags |= bwry22_tap::FLAG_TAP;
      }
      e.tap_count = this->taps_[i];
    }
    return k;
  }

 protected:
  int n_{0};
  uint32_t interval_ms_{60000};
  uint16_t tap_permille_{0};
  uint32_t rng_{1};
  std::vector<uint32_t> next_;
  std::vector<uint16_t> seq_;
  std::vector<uint8_t> taps_;
};

// ---------------------------------------------------------------- slot export (slot mode, task 4.4)
/// `slot` event fields of one used slot (contract: nfc_mode in contract numbering).
inline std::vector<KV> slot_fields(int slot, const std::string &name, const std::string &l1, const std::string &l2,
                                   const std::string &l3, const char *accent, uint16_t interval, uint8_t nfc_select,
                                   const std::string &nfc_url, const std::string &nfc_state, bool tap,
                                   bool auto_update, const char *source = "text", const std::string &url = "",
                                   uint16_t period = 0) {
  // bwry22_nfc::Mode (select order HA tag, HA tag + state, Custom URL, Keep) -> contract mode 1, 2, 3, 0
  static const uint8_t MAP[4] = {1, 2, 3, 0};
  return {{"slot", i2s(slot)},
          {"name", name},
          {"line1", l1},
          {"line2", l2},
          {"line3", l3},
          {"accent", accent},
          {"interval", i2s(interval)},
          {"nfc_mode", i2s(MAP[nfc_select < 4 ? nfc_select : 0])},
          {"nfc_url", nfc_url},
          {"nfc_state", nfc_state},
          {"tap", tap ? "1" : "0"},
          {"auto_update", auto_update ? "1" : "0"},
          // content pipeline (content_sources:): source text|dashboard|picture, image URL, refresh period (min);
          // without the pipeline the defaults text / "" / 0
          {"source", source},
          {"url", url},
          {"period", i2s(period)}};
}

}  // namespace bwry22_bridge
