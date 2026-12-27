// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Slot pool of the BWRY 2.2 HA controller: which display node (EUI-64) sits in which of the max_nodes slots
// (each slot = one ESPHome sub-device with its entities), plus the "discovered nodes" list of unknown EUIs.
// Pure logic without ESPHome / ESP-IDF dependencies so it can be unit-tested on the host
// (tests/test_bwry22_slots.py). The persisted form is Table (ESPHome preferences / NVS).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace bwry22_slots {

static constexpr int MAX_SLOTS = 16;
static constexpr uint32_t TABLE_MAGIC = 0x3153535Au;  // "ZSS1"
/// Fixed preference key of the slot table (not derived from an entity name: renames must not lose it). Also read
/// (never written) by bridge mode for the first-start import.
static constexpr uint32_t PREF_KEY = 0x6B5A5354u;
static constexpr uint8_t FAIL_NONE = 0;
static constexpr uint8_t FAIL_ROLLBACK = 1;  // node rolled back to the previous slot (trial boot never confirmed)
static constexpr uint8_t FAIL_ERRORS = 2;    // three failed transfers in a row

/// One slot as stored in flash. EUIs in on-air (little-endian) byte order; all-zero = free.
struct SlotRecord {
  uint8_t eui[8];      // node assigned to this slot
  uint8_t seed[8];     // YAML `nodes:` EUI seen for this slot at the last boot (detects YAML edits)
  uint16_t fw;         // last fw_version reported by the node (0 = never seen)
  uint16_t fw_failed;  // embedded release that failed on this node: not offered again
  uint8_t ota;         // last OTA flags reported by the node
  uint8_t fail_kind;   // FAIL_*
  uint8_t reserved[2];
};

struct Table {
  uint32_t magic;
  uint8_t n_slots;  // max_nodes when the table was written
  uint8_t reserved[3];
  SlotRecord slot[MAX_SLOTS];
};

inline bool eui_is_zero(const uint8_t *e) {
  for (int i = 0; i < 8; i++)
    if (e[i] != 0)
      return false;
  return true;
}

inline bool eui_eq(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, 8) == 0; }

/// 16 hex digits, MSB first as printed on the node -> little-endian bytes.
inline void format_eui(char out[17], const uint8_t *eui_le) {
  for (int k = 0; k < 8; k++)
    snprintf(out + 2 * k, 3, "%02x", eui_le[7 - k]);
  out[16] = 0;
}

inline int hex_val(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

/// Parse "<eui>[ <slot>]" / "<eui>@<slot>": 16 hex digits (':' '-' '.' separators ignored, MSB first), optional
/// 1-based slot number. Returns false on a malformed EUI. *slot = 0 when no slot was given, -1 when the slot part
/// is malformed.
inline bool parse_eui_slot(const std::string &text, uint8_t eui_le[8], int *slot) {
  uint8_t msb[8] = {0};
  int nd = 0;
  size_t i = 0;
  *slot = 0;
  for (; i < text.size(); i++) {
    const char c = text[i];
    if (c == ':' || c == '-' || c == '.' || (nd == 0 && (c == ' ' || c == '\t')))
      continue;
    const int v = hex_val(c);
    if (v < 0)
      break;
    if (nd >= 16)
      return false;  // more than 16 hex digits
    msb[nd / 2] = (uint8_t) ((msb[nd / 2] << 4) | v);
    nd++;
  }
  if (nd != 16)
    return false;
  for (int k = 0; k < 8; k++)
    eui_le[k] = msb[7 - k];
  // optional slot
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '@' || text[i] == ','))
    i++;
  if (i >= text.size())
    return true;
  int s = 0;
  for (; i < text.size(); i++) {
    const char c = text[i];
    if (c == ' ' || c == '\t')
      break;
    if (c < '0' || c > '9' || s > 99) {
      *slot = -1;
      return true;
    }
    s = s * 10 + (c - '0');
  }
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
    i++;
  *slot = (i == text.size() && s > 0) ? s : -1;
  return true;
}

enum AssignResult : uint8_t { ASSIGN_OK = 0, ASSIGN_ALREADY, ASSIGN_NO_FREE, ASSIGN_BAD_SLOT, ASSIGN_SLOT_BUSY, ASSIGN_BAD_EUI };

inline const char *assign_result_str(AssignResult r) {
  switch (r) {
    case ASSIGN_OK:
      return "ok";
    case ASSIGN_ALREADY:
      return "already assigned";
    case ASSIGN_NO_FREE:
      return "no free slot";
    case ASSIGN_BAD_SLOT:
      return "no such slot";
    case ASSIGN_SLOT_BUSY:
      return "slot already in use";
    default:
      return "invalid EUI";
  }
}

/// Result of applying the YAML seeds for one slot (for logging).
enum SeedAction : uint8_t { SEED_NONE = 0, SEED_INITIAL, SEED_CHANGED, SEED_MOVED };

class SlotTable {
 public:
  /// n = max_nodes. saved = table loaded from flash (nullptr / wrong magic = first boot with the slot pool).
  /// Returns the number of saved slots that were dropped because max_nodes shrank.
  int init(int n, const Table *saved) {
    if (n < 1)
      n = 1;
    if (n > MAX_SLOTS)
      n = MAX_SLOTS;
    this->n_ = n;
    memset(&this->t_, 0, sizeof(this->t_));
    this->t_.magic = TABLE_MAGIC;
    this->t_.n_slots = (uint8_t) n;
    this->had_table_ = saved != nullptr && saved->magic == TABLE_MAGIC;
    int dropped = 0;
    if (this->had_table_) {
      for (int i = 0; i < MAX_SLOTS; i++) {
        if (i < n)
          this->t_.slot[i] = saved->slot[i];
        else if (!eui_is_zero(saved->slot[i].eui))
          dropped++;
      }
    }
    return dropped;
  }

  bool had_table() const { return this->had_table_; }
  int size() const { return this->n_; }
  const Table &table() const { return this->t_; }
  const SlotRecord &rec(int i) const { return this->t_.slot[i]; }
  bool used(int i) const { return i >= 0 && i < this->n_ && !eui_is_zero(this->t_.slot[i].eui); }
  const uint8_t *eui(int i) const { return this->t_.slot[i].eui; }

  /// Pre-seed from YAML (`nodes:` entries with an EUI). seeds[i] = EUI for slot i or all-zero.
  /// First boot (no saved table): every seed is taken. Later boots: a slot whose YAML EUI changed since the last
  /// boot takes the new EUI (an explicit YAML edit wins; the EUI leaves any other slot). Unchanged seeds never
  /// override what was paired / removed in Home Assistant. actions[i] reports what happened (may be nullptr).
  bool apply_seeds(const uint8_t seeds[][8], SeedAction *actions) {
    bool changed = false;
    for (int i = 0; i < this->n_; i++) {
      SeedAction a = SEED_NONE;
      SlotRecord &r = this->t_.slot[i];
      const uint8_t *s = seeds[i];
      if (!eui_eq(r.seed, s)) {
        if (!eui_is_zero(s) && (!this->had_table_ || !eui_eq(r.eui, s))) {
          const int other = this->find(s);
          if (other >= 0 && other != i) {
            this->clear_slot_(other);
            a = SEED_MOVED;
          } else {
            a = this->had_table_ ? SEED_CHANGED : SEED_INITIAL;
          }
          if (!eui_eq(r.eui, s))
            this->set_slot_(i, s);
        }
        memcpy(r.seed, s, 8);
        changed = true;
      }
      if (actions != nullptr)
        actions[i] = a;
    }
    if (!this->had_table_)
      changed = true;
    return changed;
  }

  int find(const uint8_t *eui) const {
    if (eui_is_zero(eui))
      return -1;
    for (int i = 0; i < this->n_; i++)
      if (eui_eq(this->t_.slot[i].eui, eui))
        return i;
    return -1;
  }

  int first_free() const {
    for (int i = 0; i < this->n_; i++)
      if (eui_is_zero(this->t_.slot[i].eui))
        return i;
    return -1;
  }

  int count_used() const {
    int c = 0;
    for (int i = 0; i < this->n_; i++)
      c += this->used(i) ? 1 : 0;
    return c;
  }

  /// slot = 0-based index or -1 for the first free one. *out = slot used (or the slot already holding the EUI).
  AssignResult assign(const uint8_t *eui, int slot, int *out) {
    *out = -1;
    if (eui_is_zero(eui))
      return ASSIGN_BAD_EUI;
    const int have = this->find(eui);
    if (have >= 0) {
      *out = have;
      return ASSIGN_ALREADY;
    }
    if (slot < 0) {
      slot = this->first_free();
      if (slot < 0)
        return ASSIGN_NO_FREE;
    } else if (slot >= this->n_) {
      return ASSIGN_BAD_SLOT;
    } else if (this->used(slot)) {
      *out = slot;
      return ASSIGN_SLOT_BUSY;
    }
    this->set_slot_(slot, eui);
    *out = slot;
    return ASSIGN_OK;
  }

  bool release(int slot) {
    if (!this->used(slot))
      return false;
    this->clear_slot_(slot);
    return true;
  }

  /// Firmware bookkeeping (cached so the update entity is meaningful right after a controller restart).
  /// Returns true when the stored record changed.
  bool set_fw(int slot, uint16_t fw, uint8_t ota, uint16_t failed, uint8_t fail_kind) {
    if (!this->used(slot))
      return false;
    SlotRecord &r = this->t_.slot[slot];
    if (r.fw == fw && r.ota == ota && r.fw_failed == failed && r.fail_kind == fail_kind)
      return false;
    r.fw = fw;
    r.ota = ota;
    r.fw_failed = failed;
    r.fail_kind = fail_kind;
    return true;
  }

 protected:
  void set_slot_(int i, const uint8_t *eui) {
    SlotRecord &r = this->t_.slot[i];
    memcpy(r.eui, eui, 8);
    r.fw = 0;
    r.fw_failed = 0;
    r.ota = 0;
    r.fail_kind = FAIL_NONE;
  }
  void clear_slot_(int i) {
    SlotRecord &r = this->t_.slot[i];
    uint8_t seed[8];
    memcpy(seed, r.seed, 8);
    memset(&r, 0, sizeof(r));
    memcpy(r.seed, seed, 8);  // keep: a removed YAML node must stay removed after a reboot
  }

  Table t_{};
  int n_{0};
  bool had_table_{false};
};

/// Unknown nodes heard on the air (not in any slot), newest first. Never adopted outside pairing mode.
struct Discovered {
  uint8_t eui[8];
  uint16_t fw;
  int8_t rssi;
  uint8_t ota;
  uint32_t last_ms;
  uint32_t count;
};

class DiscoveredList {
 public:
  static constexpr int CAP = 8;

  /// Returns true when the EUI was not listed before.
  bool add(const uint8_t *eui, uint16_t fw, int8_t rssi, uint8_t ota, uint32_t now_ms) {
    int at = -1;
    for (int i = 0; i < this->n_; i++)
      if (eui_eq(this->d_[i].eui, eui))
        at = i;
    Discovered e{};
    bool fresh = at < 0;
    if (at >= 0) {
      e = this->d_[at];
      this->remove_at_(at);
    } else if (this->n_ == CAP) {
      this->n_--;  // drop the oldest
    }
    memcpy(e.eui, eui, 8);
    e.fw = fw;
    e.rssi = rssi;
    e.ota = ota;
    e.last_ms = now_ms;
    e.count++;
    memmove(&this->d_[1], &this->d_[0], sizeof(Discovered) * this->n_);
    this->d_[0] = e;
    this->n_++;
    return fresh;
  }

  bool remove(const uint8_t *eui) {
    for (int i = 0; i < this->n_; i++) {
      if (eui_eq(this->d_[i].eui, eui)) {
        this->remove_at_(i);
        return true;
      }
    }
    return false;
  }

  /// Forget entries not heard for max_age_ms.
  bool expire(uint32_t now_ms, uint32_t max_age_ms) {
    bool changed = false;
    for (int i = this->n_ - 1; i >= 0; i--) {
      if (now_ms - this->d_[i].last_ms > max_age_ms) {
        this->remove_at_(i);
        changed = true;
      }
    }
    return changed;
  }

  int size() const { return this->n_; }
  const Discovered &at(int i) const { return this->d_[i]; }

  /// "0123456789abcdef fw0004 -52dBm, ..." (newest first), at most max_len characters (Home Assistant states are
  /// limited to 255); "none" when empty.
  std::string format(size_t max_len) const {
    if (this->n_ == 0)
      return "none";
    std::string out;
    for (int i = 0; i < this->n_; i++) {
      char eui[17];
      format_eui(eui, this->d_[i].eui);
      char item[48];
      snprintf(item, sizeof(item), "%s%s fw%04x %ddBm", i ? ", " : "", eui, this->d_[i].fw, this->d_[i].rssi);
      if (out.size() + strlen(item) > max_len) {
        char more[16];
        snprintf(more, sizeof(more), " (+%d)", this->n_ - i);
        if (out.size() + strlen(more) <= max_len)
          out += more;
        break;
      }
      out += item;
    }
    return out;
  }

 protected:
  void remove_at_(int i) {
    memmove(&this->d_[i], &this->d_[i + 1], sizeof(Discovered) * (this->n_ - i - 1));
    this->n_--;
  }
  Discovered d_[CAP]{};
  int n_{0};
};

}  // namespace bwry22_slots
