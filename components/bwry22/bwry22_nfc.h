// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// NFC record of a BWRY 2.2 HA display (change nfc-dynamic-ndef, KZL v1.2): building the 176-byte NDEF image of
// tag blocks 0x01..0x0B from the slot's NFC entities, and the per-slot write policy (content stability, minimum
// write interval, retries, status text, write counter). Pure logic without ESPHome / ESP-IDF dependencies so it
// can be unit-tested on the host (tests/test_bwry22_slots.py, byte-for-byte against tools/ntag.py).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace bwry22_nfc {

static constexpr size_t IMG_LEN = 176;                  // = KZL_NFC_IMG_LEN (blocks 0x01..0x0B)
static constexpr size_t STATE_MAX = 64;                 // "NFC state" characters
static constexpr size_t URL_MAX = 200;                  // "NFC custom URL" entity length (image limit is lower)
static constexpr uint32_t STABLE_MS = 30000;            // content must be unchanged this long before a write
static constexpr uint32_t MIN_INTERVAL_DEFAULT_S = 1800;
static constexpr uint32_t MIN_INTERVAL_MIN_S = 300;     // = the display's own limit
static constexpr uint32_t MIN_INTERVAL_MAX_S = 86400;
static constexpr uint32_t RETRY_LONG_MS = 3600UL * 1000UL;
static constexpr uint32_t RETRY_LOWBAT_MS = 6UL * 3600UL * 1000UL;
static constexpr uint32_t RETRY_RATE_MS = 300UL * 1000UL;
static constexpr uint8_t TRANSIENT_MAX = 3;             // consecutive transient failures before the long back-off
static constexpr const char *HA_TAG_URI = "https://www.home-assistant.io/tag/";
static constexpr const char *TAG_ID_PREFIX = "bwry22-";

// KZL v1.2 (firmware/node_app/kzl_proto.h)
static constexpr uint8_t CAP_DRIVER = 0x01;
static constexpr uint8_t CAP_TAG = 0x02;
static constexpr uint8_t CAP_DYNAMIC = 0x04;
static constexpr uint8_t RES_OK = 0, RES_UNCHANGED = 1, RES_CRC = 2, RES_TIMEOUT = 3, RES_RATE = 4, RES_NO_TAG = 5,
                         RES_I2C = 6, RES_VERIFY = 7, RES_FORMAT = 8, RES_LOWBAT = 9, RES_POWER = 10,
                         RES_NONE = 15;

/// "NFC record" select options, in this order.
enum Mode : uint8_t { MODE_HA_TAG = 0, MODE_HA_TAG_STATE = 1, MODE_CUSTOM_URL = 2, MODE_KEEP = 3 };
static constexpr const char *MODE_NAMES[] = {"HA tag", "HA tag + state", "Custom URL", "Keep"};
/// How "HA tag + state" carries the state (design decision 4): URI query `?s=<state>` or a second NDEF Text record.
enum StateFormat : uint8_t { STATE_QUERY = 0, STATE_TEXT_RECORD = 1 };

enum BuildError : uint8_t { BUILD_OK = 0, BUILD_KEEP, BUILD_NO_EUI, BUILD_URL_EMPTY, BUILD_URL_SCHEME, BUILD_URL_CHARS,
                            BUILD_STATE_CHARS, BUILD_STATE_LONG, BUILD_TOO_LONG };

struct BuildResult {
  BuildError err{BUILD_OK};
  size_t needed{0};  // BUILD_TOO_LONG: bytes the record would need
};

inline const char *result_str(uint8_t r) {
  static const char *const R[] = {"written",        "unchanged",          "transfer CRC error", "transfer timeout",
                                  "display rate limit", "no tag",         "I2C error / phone at the tag",
                                  "verify error",   "bad record format",  "low battery",        "tag power fault"};
  return r < 11 ? R[r] : "unknown";
}

/// CRC-32 IEEE (= zlib.crc32, = kzl_crc32 on the display).
inline uint32_t crc32(const uint8_t *d, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  while (n--) {
    c ^= *d++;
    for (int k = 0; k < 8; k++)
      c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

/// Printable ASCII allowed in a URI (RFC 3986 unreserved + reserved + '%'); no spaces / quotes / <>\^`{|}.
inline bool uri_char_ok(char c) {
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
    return true;
  return strchr("-._~:/?#[]@!$&'()*+,;=%", c) != nullptr && c != 0;
}
/// URI-unreserved only (state value inside a query parameter).
inline bool state_char_ok(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
         c == '_' || c == '~';
}

/// One short NDEF record (SR, TNF well-known) header + payload into p; returns bytes written.
inline size_t put_record(uint8_t *p, bool mb, bool me, char type, const uint8_t *payload, size_t n) {
  p[0] = (uint8_t) ((mb ? 0x80 : 0) | (me ? 0x40 : 0) | 0x10 | 0x01);
  p[1] = 1;
  p[2] = (uint8_t) n;
  p[3] = (uint8_t) type;
  memcpy(p + 4, payload, n);
  return 4 + n;
}

/// URI record payload: prefix code 0x04 https:// / 0x03 http:// / 0x00 (same choice as tools/ntag.py).
inline std::string uri_payload(const std::string &uri) {
  std::string p;
  if (uri.compare(0, 8, "https://") == 0)
    p = std::string(1, '\x04') + uri.substr(8);
  else if (uri.compare(0, 7, "http://") == 0)
    p = std::string(1, '\x03') + uri.substr(7);
  else
    p = std::string(1, '\x00') + uri;
  return p;
}

/// NDEF message (one URI record, optionally + one Text record "en") as TLV 0x03 + 0xFE, zero padded to IMG_LEN.
/// tools/ntag.py encode_uri_ndef / encode_uri_text_ndef produce the same bytes.
inline BuildResult encode(const std::string &uri, const std::string *text, uint8_t out[IMG_LEN]) {
  BuildResult r;
  const std::string up = uri_payload(uri);
  std::string tp;
  if (text != nullptr)
    tp = std::string("\x02") + "en" + *text;  // status byte: UTF-8, language length 2
  const size_t msg = 4 + up.size() + (text != nullptr ? 4 + tp.size() : 0);
  const size_t need = 2 + msg + 1;  // TLV 03 len, message, FE
  if (up.size() > 0xFF || tp.size() > 0xFF || msg > 0xFE || need > IMG_LEN) {
    r.err = BUILD_TOO_LONG;
    r.needed = need;
    return r;
  }
  memset(out, 0, IMG_LEN);
  out[0] = 0x03;
  out[1] = (uint8_t) msg;
  size_t o = 2;
  o += put_record(out + o, true, text == nullptr, 'U', (const uint8_t *) up.data(), up.size());
  if (text != nullptr)
    o += put_record(out + o, false, true, 'T', (const uint8_t *) tp.data(), tp.size());
  out[o] = 0xFE;
  r.needed = need;
  return r;
}

inline std::string ha_tag_uri(const char *eui_str) { return std::string(HA_TAG_URI) + TAG_ID_PREFIX + eui_str; }

/// Image for the slot's NFC entities. eui_str = 16 lower-case hex digits ("" = free slot).
inline BuildResult build(Mode mode, const char *eui_str, const std::string &url, const std::string &state,
                         StateFormat fmt, uint8_t out[IMG_LEN]) {
  BuildResult r;
  if (mode == MODE_KEEP) {
    r.err = BUILD_KEEP;
    return r;
  }
  if (mode == MODE_CUSTOM_URL) {
    if (url.empty()) {
      r.err = BUILD_URL_EMPTY;
      return r;
    }
    if (url.compare(0, 8, "https://") != 0 && url.compare(0, 7, "http://") != 0) {
      r.err = BUILD_URL_SCHEME;
      return r;
    }
    for (char c : url)
      if (!uri_char_ok(c)) {
        r.err = BUILD_URL_CHARS;
        return r;
      }
    return encode(url, nullptr, out);
  }
  if (eui_str == nullptr || strlen(eui_str) != 16) {
    r.err = BUILD_NO_EUI;
    return r;
  }
  const std::string uri = ha_tag_uri(eui_str);
  if (mode == MODE_HA_TAG || state.empty())
    return encode(uri, nullptr, out);
  if (state.size() > STATE_MAX) {
    r.err = BUILD_STATE_LONG;
    return r;
  }
  for (char c : state)
    if (!state_char_ok(c)) {
      r.err = BUILD_STATE_CHARS;
      return r;
    }
  if (fmt == STATE_TEXT_RECORD) {
    const std::string t = "s=" + state;
    return encode(uri, &t, out);
  }
  return encode(uri + "?s=" + state, nullptr, out);
}

inline std::string build_error_str(const BuildResult &r) {
  char b[96];
  switch (r.err) {
    case BUILD_OK:
      return "ok";
    case BUILD_KEEP:
      return "keep";
    case BUILD_NO_EUI:
      return "free slot";
    case BUILD_URL_EMPTY:
      return "content error: custom URL is empty";
    case BUILD_URL_SCHEME:
      return "content error: URL must start with https:// or http://";
    case BUILD_URL_CHARS:
      return "content error: URL has characters outside URI (spaces, quotes, <>{}|\\^`)";
    case BUILD_STATE_CHARS:
      return "content error: state allows only A-Z a-z 0-9 - . _ ~";
    case BUILD_STATE_LONG:
      snprintf(b, sizeof(b), "content error: state longer than %u characters", (unsigned) STATE_MAX);
      return b;
    default:
      snprintf(b, sizeof(b), "content error: record needs %u B, only %u B fit in the tag", (unsigned) r.needed,
               (unsigned) IMG_LEN);
      return b;
  }
}

/// Write counter persisted per slot (ESPHome preferences / NVS); reset when another node takes the slot.
struct Persist {
  uint32_t magic;
  uint8_t eui[8];
  uint32_t writes;  // tag blocks written (all time, this node)
  uint32_t ops;     // successful write operations
};
static constexpr uint32_t PERSIST_MAGIC = 0x3146464Eu;  // "NFF1"
/// Stored write counter for the node eui_le (0 when the record belongs to another node / is empty).
inline uint32_t persist_writes(const Persist &p, const uint8_t eui_le[8]) {
  return p.magic == PERSIST_MAGIC && memcmp(p.eui, eui_le, 8) == 0 ? p.writes : 0;
}

/// Per-slot NFC write policy, driven by the main loop. Times in ms (millis(), wrap-safe differences).
class Policy {
 public:
  void reset() { *this = Policy(); }
  void set_min_interval_s(uint32_t s) {
    if (s < MIN_INTERVAL_MIN_S)
      s = MIN_INTERVAL_MIN_S;
    if (s > MIN_INTERVAL_MAX_S)
      s = MIN_INTERVAL_MAX_S;
    this->min_interval_ms_ = s * 1000UL;
  }
  uint32_t min_interval_s() const { return this->min_interval_ms_ / 1000UL; }

  /// Wanted image crc (0 = nothing to write: Keep, content error, free slot). A change restarts the stability time.
  void set_wanted(uint32_t crc, uint32_t now_ms) {
    if (crc == this->wanted_)
      return;
    this->wanted_ = crc;
    this->changed_ms_ = now_ms;
    this->transient_ = 0;
    if (this->retry_reason_ != RES_LOWBAT)  // new content: retry an earlier failure at once (not on low battery)
      this->retry_at_valid_ = false;
  }
  uint32_t wanted() const { return this->wanted_; }

  /// Every check-in of the node. tail = CHECKIN >= 28 bytes (v1.2).
  void on_checkin(bool tail, uint16_t fw, uint8_t caps, uint32_t ndef_crc) {
    this->seen_ = true;
    this->tail_ = tail;
    this->fw_ = fw;
    this->caps_ = tail ? caps : 0;
    this->ndef_crc_ = tail ? ndef_crc : 0;
  }
  bool supported() const { return this->tail_ && (this->caps_ & CAP_DYNAMIC); }
  bool tag_ok() const { return (this->caps_ & CAP_TAG) != 0; }
  uint32_t node_crc() const { return this->ndef_crc_; }
  bool up_to_date() const { return this->wanted_ != 0 && this->ndef_crc_ == this->wanted_; }

  /// NFC_DONE from the node. Returns blocks to add to the persistent write counter.
  /// A write that programmed blocks counts for the EEPROM limit: after success the configured minimum interval
  /// applies, after a failed / partial write only the display's own minimum (300 s) - the tag may hold an empty
  /// record until the retry, and the retries stay bounded (TRANSIENT_MAX, then RETRY_LONG_MS).
  uint32_t on_done(uint8_t result, uint8_t blocks, uint32_t now_ms, uint8_t detail = 0) {
    this->last_result_ = result;
    this->last_detail_ = detail;
    this->last_blocks_ = blocks;
    if (blocks) {
      this->last_write_ms_ = now_ms;  // EEPROM consumed: a minimum interval applies
      this->have_write_ = true;
      this->partial_ = result != RES_OK;
    }
    switch (result) {
      case RES_OK:
      case RES_UNCHANGED:
        this->transient_ = 0;
        this->retry_at_valid_ = false;
        break;
      case RES_CRC:
      case RES_TIMEOUT:
      case RES_I2C:  // radio / phone at the tag: next check-in, then back off
        if (++this->transient_ >= TRANSIENT_MAX) {
          this->transient_ = 0;
          this->retry_(now_ms, RETRY_LONG_MS, result);
        }
        break;
      case RES_RATE:
        this->retry_(now_ms, RETRY_RATE_MS, result);
        break;
      case RES_LOWBAT:
        this->retry_(now_ms, RETRY_LOWBAT_MS, result);
        break;
      default:  // no tag, verify, format, power fault
        this->retry_(now_ms, RETRY_LONG_MS, result);
        break;
    }
    return blocks;
  }

  /// Crc of the image to offer now (0 = none). The radio ISR additionally requires the node's tail and crc != this.
  uint32_t offer_crc(uint32_t now_ms) const { return this->blocker_(now_ms, nullptr) == B_NONE ? this->wanted_ : 0; }

  /// Text for the "NFC status" entity. keep = mode Keep, content = build result text when the content is invalid.
  std::string status(uint32_t now_ms, bool keep, const std::string &content_error) const {
    char b[160];
    if (!this->seen_)
      return "waiting for the first check-in";
    if (!this->tail_ || !(this->caps_ & CAP_DYNAMIC)) {
      snprintf(b, sizeof(b), "not supported (fw 0x%04x)", this->fw_);
      return b;
    }
    if (!this->tag_ok())
      return "no tag detected on the display";
    if (keep)
      return "keep (tag not changed)";
    if (!content_error.empty())
      return content_error;
    if (this->up_to_date())
      return "up to date";
    // the last NFC_DONE error is never hidden behind a pending reason
    const std::string err = this->last_error();
    if (this->ndef_crc_ == 0)
      return err.empty() ? "tag content unknown (display re-reads it)"
                         : "error: " + err + " - tag content unknown (display re-reads it)";
    uint32_t left = 0;
    switch (this->blocker_(now_ms, &left)) {
      case B_STABLE:
        if (err.empty())
          snprintf(b, sizeof(b), "pending: content must be stable 30 s (%u s left)", (unsigned) left);
        else
          snprintf(b, sizeof(b), "error: %s - new content, written once stable 30 s (%u s left)", err.c_str(),
                   (unsigned) left);
        break;
      case B_INTERVAL:
        if (err.empty())
          snprintf(b, sizeof(b), "pending: min write interval (%u s left)", (unsigned) left);
        else
          snprintf(b, sizeof(b), "error: %s - retry in %u s", err.c_str(), (unsigned) left);
        break;
      case B_RETRY:
        snprintf(b, sizeof(b), "error: %s - retry in %u s",
                 err.empty() ? result_str(this->retry_reason_) : err.c_str(), (unsigned) left);
        break;
      default:
        if (!err.empty())
          snprintf(b, sizeof(b), "error: %s - retry at the next check-in", err.c_str());
        else
          snprintf(b, sizeof(b), "write requested at the next check-in");
        break;
    }
    return b;
  }
  uint8_t last_result() const { return this->last_result_; }
  uint8_t last_detail() const { return this->last_detail_; }
  uint8_t last_blocks() const { return this->last_blocks_; }

  /// Last NFC_DONE failure with its detail, "" after success / unchanged / none. E.g.
  /// "I2C error / phone at the tag at block 0x04, 1 block written".
  std::string last_error() const {
    if (this->last_result_ == RES_NONE || this->last_result_ <= RES_UNCHANGED)
      return "";
    return error_text(this->last_result_, this->last_detail_, this->last_blocks_);
  }
  static std::string error_text(uint8_t result, uint8_t detail, uint8_t blocks) {
    char b[120];
    int n = snprintf(b, sizeof(b), "%s", result_str(result));
    if (detail >= 0x01 && detail <= 0x0B)
      n += snprintf(b + n, sizeof(b) - n, " at block 0x%02x", detail);
    else if (detail == 0xFE)
      n += snprintf(b + n, sizeof(b) - n, " (NS_REG: phone at the tag?)");
    else if (detail == 0xFF)
      n += snprintf(b + n, sizeof(b) - n, " (final check after power cycle)");
    if (blocks)
      snprintf(b + n, sizeof(b) - n, ", %u block%s written", (unsigned) blocks, blocks == 1 ? "" : "s");
    return b;
  }

 protected:
  enum Blocker : uint8_t { B_NONE = 0, B_NOTHING, B_STABLE, B_INTERVAL, B_RETRY };
  Blocker blocker_(uint32_t now_ms, uint32_t *left_s) const {
    if (this->wanted_ == 0 || !this->supported() || !this->tag_ok() || this->ndef_crc_ == 0 ||
        this->ndef_crc_ == this->wanted_)
      return B_NOTHING;
    uint32_t left = 0;
    Blocker bl = B_NONE;
    if (now_ms - this->changed_ms_ < STABLE_MS) {
      bl = B_STABLE;
      left = STABLE_MS - (now_ms - this->changed_ms_);
    } else if (this->have_write_ && now_ms - this->last_write_ms_ < this->gap_ms_()) {
      bl = B_INTERVAL;
      left = this->gap_ms_() - (now_ms - this->last_write_ms_);
    } else if (this->retry_at_valid_ && (int32_t) (now_ms - this->retry_at_ms_) < 0) {
      bl = B_RETRY;
      left = this->retry_at_ms_ - now_ms;
    }
    if (left_s != nullptr)
      *left_s = (left + 999) / 1000;
    return bl;
  }
  uint32_t gap_ms_() const { return this->partial_ ? MIN_INTERVAL_MIN_S * 1000UL : this->min_interval_ms_; }
  void retry_(uint32_t now_ms, uint32_t delay_ms, uint8_t why) {
    this->retry_at_ms_ = now_ms + delay_ms;
    this->retry_at_valid_ = true;
    this->retry_reason_ = why;
  }

  uint32_t wanted_{0};
  uint32_t changed_ms_{0};
  uint32_t min_interval_ms_{MIN_INTERVAL_DEFAULT_S * 1000UL};
  bool have_write_{false};
  uint32_t last_write_ms_{0};
  bool partial_{false};  // the last write that programmed blocks failed: only the display's 300 s gap applies
  bool retry_at_valid_{false};
  uint32_t retry_at_ms_{0};
  uint8_t retry_reason_{RES_NONE};
  uint8_t transient_{0};
  uint8_t last_result_{RES_NONE};
  uint8_t last_detail_{0};
  uint8_t last_blocks_{0};
  bool seen_{false};
  bool tail_{false};
  uint16_t fw_{0};
  uint8_t caps_{0};
  uint32_t ndef_crc_{0};
};

}  // namespace bwry22_nfc
