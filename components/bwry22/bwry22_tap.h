// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// NFC tap event of a BWRY 2.2 HA display (change nfc-tap-event, display fw >= 0x0008): deduplication of TAP
// check-ins by the tap counter, the "tap" / "tap_late" decision, the config byte of the CHECKIN_RSP and the
// controller's tap listen windows. Pure logic without ESPHome / ESP-IDF dependencies so it can be unit-tested on
// the host (tests/test_bwry22_slots.py -> tests/bwry22_tap_host.cpp).
//
// Hearing an unscheduled TAP CHECKIN: the C6 shares one RF front-end between Wi-Fi and 802.15.4; outside the
// listen-priority windows of the scheduler (predicted check-ins, transfers, hunting) 802.15.4 frames are mostly
// lost. While at least one tap-capable display with taps on is assigned, the scheduler therefore also listens with
// high priority for >= LISTEN_WINDOW_MS at least every LISTEN_PERIOD_MS start to start (~15 % of the air time; since
// controller-bridge-mode group 9 without a fixed phase - bwry22_sched.h tap_chain() plans them around the predicted
// check-in windows, which count as tap windows), and the display repeats its TAP CHECKIN every 80-95 ms for up to
// 1 s (firmware/node_app/tap.h: TAP_CTRL_* must equal these values, tests/test_tap_node.py checks it and that every
// phase is heard). in_listen_window() is the fixed pattern of the same timing (host tests).
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace bwry22_tap {

static constexpr uint8_t CAP_TAP = 0x08;          // CHECKIN byte 20 bit3 (KZL_NFC_CAP_TAP)
static constexpr uint8_t ST_THROTTLE = 0x20;      // CHECKIN byte 21 bit5 (KZL_NFC_ST_TAP_THROTTLE)
static constexpr uint8_t FLAG_FIRST = 0x01;       // CHECKIN byte 15 bit0
static constexpr uint8_t FLAG_TAP = 0x02;         // CHECKIN byte 15 bit1 (KZL_FLAG_TAP)
static constexpr uint8_t CFG_VALID = 0x01;        // CHECKIN_RSP byte 10 (KZL_NFC_CFG_*)
static constexpr uint8_t CFG_TAP = 0x02;
static constexpr uint16_t FW_TAP_MIN = 0x0008;    // first display firmware with tap events
static constexpr uint32_t LISTEN_PERIOD_MS = 800;   // = TAP_CTRL_PERIOD_MS (display)
static constexpr uint32_t LISTEN_WINDOW_MS = 120;   // = TAP_CTRL_WINDOW_MS (display)
static constexpr uint8_t FEEDBACK_LED_MASK = 0x02;  // green
static constexpr uint16_t FEEDBACK_LED_MS = 100;

static constexpr uint8_t EV_TAP = 0x01;           // reported by a TAP CHECKIN
static constexpr uint8_t EV_TAP_LATE = 0x02;      // seen only as a counter increase

/// Controller time (esp_timer, us) inside a tap listen window.
inline bool in_listen_window(int64_t now_us) {
  return (uint64_t) (now_us / 1000) % LISTEN_PERIOD_MS < LISTEN_WINDOW_MS;
}

/// CHECKIN_RSP byte 10 for a slot with the "NFC tap" switch in state on.
inline uint8_t rsp_config(bool tap_on) { return (uint8_t) (CFG_VALID | (tap_on ? CFG_TAP : 0)); }

/// Per-slot tap state, driven by every CHECKIN event of the slot's display (main loop).
class Tracker {
 public:
  void reset() { *this = Tracker(); }

  /// Returns EV_TAP and/or EV_TAP_LATE (0 = nothing new). tail = CHECKIN >= 28 bytes.
  uint8_t on_checkin(bool tail, uint16_t fw, uint8_t caps, uint8_t state, uint8_t flags, uint8_t count) {
    this->seen_ = true;
    this->fw_ = fw;
    this->capable_ = tail && (caps & CAP_TAP) != 0;
    this->throttled_ = this->capable_ && (state & ST_THROTTLE) != 0;
    if (!this->capable_) {  // older display: the event entity exists but never fires
      this->have_ = false;
      return 0;
    }
    const bool tap = (flags & FLAG_TAP) != 0;
    // display restarted (its counter starts at 0) or the controller restarted: new baseline
    if ((flags & FLAG_FIRST) || !this->have_) {
      this->have_ = true;
      this->last_ = count;
      return tap ? EV_TAP : 0;
    }
    if (count == this->last_)
      return 0;  // periodic check-in without a new tap, or a repeated TAP CHECKIN (reply lost)
    const uint8_t diff = (uint8_t) (count - this->last_);
    this->last_ = count;
    if (!tap)
      return EV_TAP_LATE;  // the TAP burst was not heard: one late event per periodic check-in
    return diff > 1 ? (uint8_t) (EV_TAP | EV_TAP_LATE) : EV_TAP;
  }

  bool seen() const { return this->seen_; }
  bool capable() const { return this->capable_; }
  bool throttled() const { return this->throttled_; }

  /// The scheduler should open tap listen windows for this slot. Before the first check-in since the
  /// controller started, the firmware version cached in NVS decides (fw >= 0x0008).
  bool listen_wanted(bool tap_on, uint16_t cached_fw) const {
    if (!tap_on)
      return false;
    return this->seen_ ? this->capable_ : cached_fw >= FW_TAP_MIN;
  }

  /// Suffix for the "NFC status" text ("" = nothing to add).
  std::string status_note(bool tap_on) const {
    if (!this->seen_)
      return "";
    if (!this->capable_) {
      char b[48];
      snprintf(b, sizeof(b), "taps not supported (fw 0x%04x)", this->fw_);
      return b;
    }
    if (!tap_on)
      return "taps off";
    if (this->throttled_)
      return "taps throttled (30 per hour)";
    return "";
  }

 protected:
  bool seen_{false};
  bool capable_{false};
  bool throttled_{false};
  bool have_{false};
  uint8_t last_{0};
  uint16_t fw_{0};
};

}  // namespace bwry22_tap
