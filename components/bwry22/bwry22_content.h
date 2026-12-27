// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Image pipeline of the BWRY 2.2 HA controller (change ha-image-pipeline, slot mode, YAML option content_sources:):
// per-slot content source (Tekst / Dashboard / Grafika), refresh schedule (interval, hours window, prefetch just
// before the slot's predicted check-in, retry >= 5 min after an error), the download queue (one download at a time,
// manual before periodic, then by predicted check-in) and the pool of K frame buffers (frames downloaded but not yet
// taken over by their slot wait in it; a full pool makes the next download wait).
// Pure logic without ESPHome / ESP-IDF dependencies so it can be tested on the host (tests/test_bwry22_content.py).
#pragma once

#include <cstdint>
#include <cstring>

namespace bwry22_content {

static constexpr int MAX_SLOTS = 16;
static constexpr int POOL_MAX = 4;
static constexpr uint32_t MIN_MS = 60u * 1000u;
static constexpr uint32_t RETRY_MS = 5u * MIN_MS;     // after an error: retry at the earliest after 5 min
static constexpr int64_t PREFETCH_MS = 60 * 1000;      // periodic download at most this long before the check-in
static constexpr uint32_t HEAP_BLOCK_MIN = 64u * 1024u;  // largest free block needed to start a download

enum Source : uint8_t { SRC_TEXT = 0, SRC_DASHBOARD = 1, SRC_GRAPHIC = 2, SRC_COUNT };
static constexpr const char *SOURCE_NAMES[SRC_COUNT] = {"Tekst", "Dashboard", "Grafika"};

enum Result : uint8_t {
  R_FRAME_OK = 0,        // frame decoded
  R_ERR_CONNECT,   // no connection / DNS / socket
  R_ERR_HTTP,      // HTTP status != 200
  R_ERR_DECODE,    // not a PNG / damaged PNG
  R_ERR_TOO_BIG,   // more data than the limit
  R_ERR_TIMEOUT,   // no answer within fetch_timeout
  R_ERR_MEMORY,    // largest free block below HEAP_BLOCK_MIN / decoder allocation failed
};

/// Address check before any request (spec: http:// or https:// only).
inline bool url_ok(const char *u) {
  return u != nullptr && (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0) &&
         strlen(u) > (u[4] == 's' ? 8u : 7u);
}

/// Hours window [from, to) in full hours; from == to = the whole day; from > to wraps over midnight (22-6).
/// hour < 0 (no valid clock yet): the window does not block.
inline bool in_hours(int from, int to, int hour) {
  if (hour < 0 || from == to)
    return true;
  if (from < to)
    return hour >= from && hour < to;
  return hour >= from || hour < to;
}

struct Slot {
  // settings (entities of the slot)
  uint8_t source{SRC_TEXT};
  uint16_t interval_min{15};  // 0 = on request only (Render dashboard / new address / source switch)
  uint8_t hour_from{0};
  uint8_t hour_to{0};
  bool skip_unchanged{true};
  bool url_valid{false};
  bool enabled{true};     // the slot holds a display (a free slot downloads nothing)
  // state
  bool fetched{false};    // a download finished since boot / since the address or source changed
  uint32_t last_ms{0};    // start of the last finished download
  uint32_t fails{0};      // errors in a row
  uint32_t retry_ms{0};   // earliest retry after an error
  bool have_crc{false};   // a frame was handed to the slot
  uint32_t crc{0};        // ... its CRC
  bool queued{false};
  bool manual{false};
  bool active{false};     // downloading now
  int8_t buf{-1};         // pool buffer holding a frame the slot has not taken over yet
  uint32_t seq{0};        // queue order of manual requests (FIFO)
  int64_t key{0};         // queue order of periodic requests (ms until the predicted check-in)
};

/// What the scheduler decided for one finished download.
enum Delivery : uint8_t { DLV_NONE = 0, DLV_NEW = 1, DLV_SAME = 2 };

class Pipeline {
 public:
  void configure(int n_slots, int pool) {
    this->n_ = n_slots < MAX_SLOTS ? n_slots : MAX_SLOTS;
    this->pool_ = pool < 1 ? 1 : (pool > POOL_MAX ? POOL_MAX : pool);
    for (int b = 0; b < POOL_MAX; b++)
      this->owner_[b] = -1;
  }
  int slots() const { return this->n_; }
  int pool_size() const { return this->pool_; }
  Slot &slot(int i) { return this->s_[i]; }
  const Slot &slot(int i) const { return this->s_[i]; }

  /// Settings changed in a way that makes the current image invalid (address / source): fetch again soon.
  void invalidate(int i) {
    Slot &s = this->s_[i];
    s.fetched = false;
    s.fails = 0;
    s.have_crc = false;
  }

  /// Manual request (Render dashboard, new address, source switched to an image source). False when the slot has
  /// no image source or no valid address (the caller writes the status).
  bool request(int i) {
    Slot &s = this->s_[i];
    if (s.source == SRC_TEXT || !s.url_valid || !s.enabled)
      return false;
    s.fails = 0;  // a manual request does not wait for the error retry
    if (s.active)
      return true;  // running now; the result counts
    if (!s.queued)
      this->n_queued_++;
    s.queued = true;
    s.manual = true;
    s.seq = ++this->seq_;
    return true;
  }

  /// Periodic part, every tick: queue the slots that are due. hour = local hour (-1 unknown), next_in_ms(i) = ms
  /// until slot i's predicted check-in (-1 unknown / not predicted).
  template<typename F> void tick(uint32_t now_ms, int hour, F next_in_ms) {
    for (int i = 0; i < this->n_; i++) {
      Slot &s = this->s_[i];
      if (s.source == SRC_TEXT || !s.url_valid || !s.enabled || s.queued || s.active)
        continue;
      if (s.fails > 0) {
        if ((int32_t) (now_ms - s.retry_ms) < 0)
          continue;
      } else if (s.fetched) {
        if (s.interval_min == 0 || now_ms - s.last_ms < (uint32_t) s.interval_min * MIN_MS)
          continue;
      }
      if (!in_hours(s.hour_from, s.hour_to, hour))
        continue;
      const int64_t nx = next_in_ms(i);
      // periodic refresh just before the check-in (the frame is fresh and does not wait in the pool); the first
      // image after boot / a change and retries do not wait
      if (s.fetched && s.fails == 0 && nx > PREFETCH_MS)
        continue;
      s.queued = true;
      s.manual = false;
      s.key = nx < 0 ? INT64_MAX / 2 : nx;
      this->n_queued_++;
    }
  }

  /// Next download to start (-1: none / busy / no free pool buffer). buf = the pool buffer it decodes into.
  int next_job(bool busy, int *buf) {
    if (busy || this->n_queued_ == 0)
      return -1;
    int b = -1;
    for (int k = 0; k < this->pool_; k++)
      if (this->owner_[k] < 0) {
        b = k;
        break;
      }
    if (b < 0)
      return -1;  // pool full: wait until a slot takes over its frame
    int best = -1;
    for (int i = 0; i < this->n_; i++) {
      const Slot &s = this->s_[i];
      if (!s.queued)
        continue;
      if (best < 0 || better_(s, this->s_[best]))
        best = i;
    }
    if (best < 0)
      return -1;
    Slot &s = this->s_[best];
    s.queued = false;
    s.manual = false;
    s.active = true;
    this->n_queued_--;
    this->owner_[b] = best;
    *buf = b;
    return best;
  }

  /// A download finished. Returns DLV_NEW when the frame in buf goes to the slot (buf stays reserved for it until
  /// release()), DLV_SAME when it equals the last one (skip unchanged on; buf freed), DLV_NONE on an error (buf
  /// freed, retry >= 5 min, other slots go on).
  Delivery finished(int i, int buf, Result r, uint32_t crc, uint32_t start_ms, uint32_t now_ms) {
    Slot &s = this->s_[i];
    s.active = false;
    s.fetched = true;
    s.last_ms = start_ms;
    if (r != R_FRAME_OK) {
      s.fails++;
      s.retry_ms = now_ms + RETRY_MS;
      this->release(buf);
      return DLV_NONE;
    }
    s.fails = 0;
    if (s.skip_unchanged && s.have_crc && crc == s.crc) {
      this->release(buf);
      return DLV_SAME;
    }
    if (s.buf >= 0 && s.buf != buf)
      this->release(s.buf);  // an older frame the slot never took over
    s.buf = (int8_t) buf;
    s.crc = crc;
    s.have_crc = true;
    return DLV_NEW;
  }

  /// The slot took over (or dropped) the frame in buf.
  void release(int buf) {
    if (buf < 0 || buf >= POOL_MAX)
      return;
    const int o = this->owner_[buf];
    this->owner_[buf] = -1;
    if (o >= 0 && this->s_[o].buf == buf)
      this->s_[o].buf = -1;
  }

  int pool_used() const {
    int u = 0;
    for (int k = 0; k < this->pool_; k++)
      u += this->owner_[k] >= 0 ? 1 : 0;
    return u;
  }
  int queued() const { return this->n_queued_; }

 protected:
  static bool better_(const Slot &a, const Slot &b) {
    if (a.manual != b.manual)
      return a.manual;
    if (a.manual)
      return a.seq < b.seq;
    return a.key < b.key;
  }

  Slot s_[MAX_SLOTS]{};
  int8_t owner_[POOL_MAX]{-1, -1, -1, -1};
  int n_{0};
  int pool_{2};
  int n_queued_{0};
  uint32_t seq_{0};
};

}  // namespace bwry22_content
