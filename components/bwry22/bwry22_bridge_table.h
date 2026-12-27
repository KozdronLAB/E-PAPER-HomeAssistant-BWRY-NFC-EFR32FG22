// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Bridge table of the BWRY 2.2 HA controller in bridge mode (bwry22: mode: bridge, design decision 2): up to
// max_nodes display nodes without per-node entities, persisted in NVS in chunks of 7 records (224 B + CRC, under the
// 255 B record limit of ESPHome preferences) plus a header ("ZBR1", format version, generation, max_nodes). Only
// dirty chunks are written. First start in bridge mode imports the slot table (design decision 3) without touching
// it. Pure logic without ESPHome / ESP-IDF dependencies (tests/test_bwry22_bridge.py).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "bwry22_slots.h"

namespace bwry22_bridge {

static constexpr uint32_t TABLE_MAGIC = 0x3152425Au;  // "ZBR1"
static constexpr uint8_t TABLE_VERSION = 1;
static constexpr int REC_PER_CHUNK = 7;
static constexpr int MAX_NODES_LIMIT = 256;
static constexpr int MAX_CHUNKS = (MAX_NODES_LIMIT + REC_PER_CHUNK - 1) / REC_PER_CHUNK;  // 37
// Record flags
static constexpr uint8_t F_IMAGE = 0x01;          // frames are sent to this display
static constexpr uint8_t F_TAP = 0x02;            // NFC tap events on
static constexpr uint8_t F_TAP_FEEDBACK = 0x04;   // green LED on a tap
static constexpr uint8_t F_AUTO_UPDATE = 0x08;    // install a newer embedded release automatically
static constexpr uint8_t F_DEFAULT = F_IMAGE | F_TAP;
// Header flags
static constexpr uint8_t H_IMPORTED = 0x01;  // slot table imported (or there was none) - never again

/// One display node (32 B). EUI in on-air (little-endian) order, all-zero = free entry.
struct Record {
  uint8_t eui[8];
  uint16_t interval;          // interval set by HA (5..3600 s), 0 = keep the node's own
  uint16_t fw;                // last fw_version reported (0 = never seen)
  uint16_t fw_failed;         // embedded release that failed on this node: not offered again
  uint8_t ota;                // last OTA flags
  uint8_t fail_kind;          // bwry22_core::FAIL_*
  uint8_t flags;              // F_*
  uint8_t origin_slot;        // 0 = added in bridge mode, 1..16 = imported from this slot
  uint8_t nfc_mode;           // contract mode 0..3 of the last bwry22_set_nfc
  uint8_t reserved1;
  uint32_t nfc_crc;           // NFC record wanted by HA (0 = none) - the record itself lives in HA
  uint16_t nfc_min_interval;  // s, 0 = default
  uint16_t seen_interval;     // last interval reported by the node (hunt cycle after a restart)
  uint8_t reserved[4];
};
static_assert(sizeof(Record) == 32, "bridge record must stay 32 B");

struct Chunk {
  Record rec[REC_PER_CHUNK];
  uint32_t crc;  // CRC-32 of rec[]
};
static_assert(sizeof(Chunk) <= 255, "a chunk must fit one ESPHome preference record (255 B)");

struct Header {
  uint32_t magic;
  uint8_t version;
  uint8_t flags;  // H_*
  uint16_t max_nodes;
  uint32_t generation;
  uint16_t count;
  uint16_t reserved;
};
static_assert(sizeof(Header) == 16, "bridge header must stay 16 B");

inline uint32_t crc32(const void *data, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  const uint8_t *b = static_cast<const uint8_t *>(data);
  for (size_t i = 0; i < n; i++) {
    c ^= b[i];
    for (int k = 0; k < 8; k++)
      c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

inline bool eui_zero(const uint8_t *e) {
  for (int i = 0; i < 8; i++)
    if (e[i])
      return false;
  return true;
}

/// Persistence of the table (NVS preferences on the controller, a map in the host tests).
class Store {
 public:
  virtual bool load_header(Header *h) = 0;
  virtual bool save_header(const Header &h) = 0;
  virtual bool load_chunk(int i, Chunk *c) = 0;
  virtual bool save_chunk(int i, const Chunk &c) = 0;
};

enum LoadResult : uint8_t { LOAD_FRESH = 0, LOAD_OK };
enum AddResult : uint8_t { ADD_OK = 0, ADD_EXISTS, ADD_FULL, ADD_BAD_EUI };

/// Table with compile-time capacity CAP (= radio table size); max_nodes <= CAP is the configured limit.
template<int CAP> class Table {
  static_assert(CAP >= 1 && CAP <= MAX_NODES_LIMIT, "bridge table capacity 1..256");

 public:
  static constexpr int CHUNKS = (CAP + REC_PER_CHUNK - 1) / REC_PER_CHUNK;

  /// Load from the store. Returns LOAD_FRESH when there is no (valid) header: empty table, nothing written yet.
  /// corrupt = chunks whose CRC / load failed (their entries are dropped), dropped = entries beyond max_nodes.
  LoadResult load(Store &st, int max_nodes, int *corrupt = nullptr, int *dropped = nullptr) {
    memset(this->rec_, 0, sizeof(this->rec_));
    this->max_ = max_nodes < 1 ? 1 : (max_nodes > CAP ? CAP : max_nodes);
    this->dirty_ = 0;
    int bad = 0, drop = 0;
    Header h{};
    if (!st.load_header(&h) || h.magic != TABLE_MAGIC || h.version != TABLE_VERSION) {
      this->hdr_ = Header{TABLE_MAGIC, TABLE_VERSION, 0, (uint16_t) this->max_, 0, 0, 0};
      this->hdr_dirty_ = true;
      // every chunk is written (empty) at the first flush: chunks left by an older table (header lost or of another
      // format version) must not come back at the next load (found on the bench, controller-bridge-mode 7.1)
      const int chunks = (this->max_ + REC_PER_CHUNK - 1) / REC_PER_CHUNK;
      this->dirty_ = chunks >= 64 ? ~0ULL : ((1ULL << chunks) - 1);
      if (corrupt)
        *corrupt = 0;
      if (dropped)
        *dropped = 0;
      return LOAD_FRESH;
    }
    this->hdr_ = h;
    const int stored = h.max_nodes > CAP ? CAP : h.max_nodes;
    const int chunks = (stored + REC_PER_CHUNK - 1) / REC_PER_CHUNK;
    for (int c = 0; c < chunks && c < CHUNKS; c++) {
      Chunk ch{};
      if (!st.load_chunk(c, &ch) || crc32(ch.rec, sizeof(ch.rec)) != ch.crc) {
        bad++;
        this->dirty_ |= 1ULL << c;  // rewritten empty
        continue;
      }
      for (int k = 0; k < REC_PER_CHUNK; k++) {
        const int i = c * REC_PER_CHUNK + k;
        if (i >= CAP)
          break;
        if (eui_zero(ch.rec[k].eui))
          continue;
        if (i >= this->max_) {
          drop++;
          this->dirty_ |= 1ULL << c;
          continue;
        }
        this->rec_[i] = ch.rec[k];
      }
    }
    if (bad || drop || h.max_nodes != this->max_) {
      this->hdr_.generation += (bad || drop) ? 1 : 0;
      this->hdr_.max_nodes = (uint16_t) this->max_;
      this->hdr_dirty_ = true;
    }
    this->hdr_.count = (uint16_t) this->count();
    if (corrupt)
      *corrupt = bad;
    if (dropped)
      *dropped = drop;
    return LOAD_OK;
  }

  /// First start in bridge mode: every used slot becomes an entry with origin_slot = slot number, firmware state
  /// copied; interval / NFC unknown (0). The slot table itself is only read. Idempotent (no duplicates).
  int import_slots(const bwry22_slots::Table *slots) {
    int n = 0;
    if (slots != nullptr && slots->magic == bwry22_slots::TABLE_MAGIC) {
      const int ns = (int) (sizeof(slots->slot) / sizeof(slots->slot[0]));
      for (int i = 0; i < ns && i < slots->n_slots; i++) {
        const bwry22_slots::SlotRecord &s = slots->slot[i];
        if (eui_zero(s.eui))
          continue;
        int idx = -1;
        const AddResult r = this->add(s.eui, (uint8_t) (i + 1), &idx);
        if (r != ADD_OK && r != ADD_EXISTS)
          continue;
        Record &x = this->rec_[idx];
        x.fw = s.fw;
        x.ota = s.ota;
        x.fw_failed = s.fw_failed;
        x.fail_kind = s.fail_kind;
        x.origin_slot = (uint8_t) (i + 1);
        this->mark_dirty(idx);
        n += r == ADD_OK ? 1 : 0;
      }
    }
    this->hdr_.flags |= H_IMPORTED;
    this->hdr_dirty_ = true;
    return n;
  }

  int max_nodes() const { return this->max_; }
  uint32_t generation() const { return this->hdr_.generation; }
  bool imported() const { return (this->hdr_.flags & H_IMPORTED) != 0; }
  bool used(int i) const { return i >= 0 && i < this->max_ && !eui_zero(this->rec_[i].eui); }
  Record &at(int i) { return this->rec_[i]; }
  const Record &at(int i) const { return this->rec_[i]; }
  int count() const {
    int n = 0;
    for (int i = 0; i < this->max_; i++)
      n += eui_zero(this->rec_[i].eui) ? 0 : 1;
    return n;
  }
  bool full() const { return this->count() >= this->max_; }
  int find(const uint8_t *eui) const {
    for (int i = 0; i < this->max_; i++)
      if (!eui_zero(this->rec_[i].eui) && memcmp(this->rec_[i].eui, eui, 8) == 0)
        return i;
    return -1;
  }

  /// Add (lowest free entry). Existing EUI -> ADD_EXISTS with its index. Generation +1 on a new entry.
  AddResult add(const uint8_t *eui, uint8_t origin_slot, int *idx) {
    if (eui_zero(eui))
      return ADD_BAD_EUI;
    const int f = this->find(eui);
    if (f >= 0) {
      *idx = f;
      return ADD_EXISTS;
    }
    for (int i = 0; i < this->max_; i++) {
      if (!eui_zero(this->rec_[i].eui))
        continue;
      Record r{};
      memcpy(r.eui, eui, 8);
      r.flags = F_DEFAULT;
      r.origin_slot = origin_slot;
      this->rec_[i] = r;
      this->mark_dirty(i);
      this->bump_();
      *idx = i;
      return ADD_OK;
    }
    return ADD_FULL;
  }

  /// Remove; returns the freed index (-1 = unknown EUI). Generation +1.
  int remove(const uint8_t *eui, uint8_t *origin_slot = nullptr) {
    const int i = this->find(eui);
    if (i < 0)
      return -1;
    if (origin_slot)
      *origin_slot = this->rec_[i].origin_slot;
    memset(&this->rec_[i], 0, sizeof(Record));
    this->mark_dirty(i);
    this->bump_();
    return i;
  }

  void mark_dirty(int i) {
    if (i >= 0 && i < CAP)
      this->dirty_ |= 1ULL << (i / REC_PER_CHUNK);
  }
  bool dirty() const { return this->dirty_ != 0 || this->hdr_dirty_; }

  /// Write dirty chunks, then the header. Returns the number of chunks written (-1 on a store error).
  int flush(Store &st) {
    int n = 0;
    for (int c = 0; c < CHUNKS; c++) {
      if (!(this->dirty_ & (1ULL << c)))
        continue;
      Chunk ch{};
      for (int k = 0; k < REC_PER_CHUNK; k++) {
        const int i = c * REC_PER_CHUNK + k;
        if (i < CAP)
          ch.rec[k] = this->rec_[i];
      }
      ch.crc = crc32(ch.rec, sizeof(ch.rec));
      if (!st.save_chunk(c, ch))
        return -1;
      this->dirty_ &= ~(1ULL << c);
      n++;
    }
    if (this->hdr_dirty_) {
      this->hdr_.count = (uint16_t) this->count();
      if (!st.save_header(this->hdr_))
        return -1;
      this->hdr_dirty_ = false;
    }
    return n;
  }

 protected:
  void bump_() {
    this->hdr_.generation++;
    this->hdr_dirty_ = true;
  }
  Record rec_[CAP]{};
  int max_{CAP};
  Header hdr_{TABLE_MAGIC, TABLE_VERSION, 0, CAP, 0, 0, 0};
  bool hdr_dirty_{false};
  uint64_t dirty_{0};
  static_assert(CHUNKS <= 64, "dirty mask");
};

}  // namespace bwry22_bridge
