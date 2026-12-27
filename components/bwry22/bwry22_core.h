// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Per-display state of the shared radio core, without entities (both controller modes): firmware update state
// machine (KZL v1.1, docs/ota.md), NFC record write policy (bwry22_nfc.h) and tap tracker (bwry22_tap.h).
// The slot front (Bwry22Node: entities) and the bridge front (bwry22_bridge: API actions / events) both own one
// NodeCore per display and publish its state their own way. Pure logic, tested on the host
// (tests/test_bwry22_core.py).
#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "bwry22_nfc.h"
#include "bwry22_tap.h"

namespace bwry22_core {

// KZL v1.1 CHECKIN byte 18 (docs/protocol-v1.md)
static constexpr uint8_t OTA_CAPABLE = 0x01;
static constexpr uint8_t OTA_SLOT_B = 0x02;
static constexpr uint8_t OTA_TRIAL = 0x04;
static constexpr uint8_t OTA_ROLLBACK = 0x08;
static constexpr uint16_t FW_IMAGE_MIN = 0x0002;  // node_image (Etap 3); node_checkin = 0x0001 has no image path
static constexpr uint16_t FW_OTA_MIN = 0x0003;    // node_app (A/B bootloader); older nodes are never offered firmware
static constexpr uint16_t FW_NFC_MIN = 0x0006;    // NFC record (v1.2)
// why an embedded release is not offered again (persisted per node: slot table / bridge table)
static constexpr uint8_t FAIL_NONE = 0;
static constexpr uint8_t FAIL_ROLLBACK = 1;  // node rolled back to the previous slot (trial boot never confirmed)
static constexpr uint8_t FAIL_ERRORS = 2;    // three failed transfers in a row
// FW_DONE result codes
static constexpr uint8_t FWR_OK = 0, FWR_LOWBAT = 5, FWR_REFUSED = 6;

static constexpr int LOG_E = 1, LOG_W = 2, LOG_I = 3, LOG_D = 4;
/// Log hook (set by the ESPHome component; the host tests collect the lines). Default: silent.
using LogFn = void (*)(int level, const char *fmt, va_list args);
inline LogFn &log_fn() {
  static LogFn fn = nullptr;
  return fn;
}
inline void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
inline void log(int level, const char *fmt, ...) {
  if (log_fn() == nullptr)
    return;
  va_list ap;
  va_start(ap, fmt);
  log_fn()(level, fmt, ap);
  va_end(ap);
}

/// Front callbacks of the firmware state machine.
class FwSink {
 public:
  /// Radio table: offer the embedded release to this node at its next check-in (or stop offering).
  virtual void fw_wanted(bool on) = 0;
  /// Persist fw / ota / failed version / fail kind (slot table or bridge table).
  virtual void fw_store() = 0;
};

enum InstallResult : uint8_t { INSTALL_OK = 0, INSTALL_NO_RELEASE, INSTALL_UNSUPPORTED, INSTALL_CURRENT };

/// Firmware update state of one display (was Bwry22Node::fw_* before the shared core).
class FwCore {
 public:
  uint32_t retry_at_ms{0};
  float progress{0};
  uint16_t installed{0};
  uint16_t failed_version{0};  // release that rolled back / failed 3x on this node: not offered again
  uint8_t ota{0};
  uint8_t bl_ver{0};
  uint8_t fail_kind{FAIL_NONE};
  uint8_t failures{0};
  bool cached{false};        // installed / ota come from NVS (node not heard since the restart)
  bool requested{false};
  bool reboot_wait{false};   // FW_DONE OK seen, waiting for the check-in of the new image
  bool trial_wait{false};    // new image runs its trial boot, confirmation not seen yet
  bool auto_update{false};

  /// New node / free slot (keeps the auto_update setting).
  void reset() {
    const bool au = this->auto_update;
    *this = FwCore();
    this->auto_update = au;
  }
  /// Last firmware state from NVS: meaningful (and Install works) before the first check-in after a restart.
  void restore(uint16_t fw, uint8_t ota_flags, uint16_t failed, uint8_t kind) {
    if (fw != 0) {
      this->installed = fw;
      this->ota = ota_flags;
      this->cached = true;
    }
    this->failed_version = failed;
    this->fail_kind = kind;
  }
  bool capable() const { return this->installed >= FW_OTA_MIN && (this->ota & OTA_CAPABLE); }
  bool rollback_active(uint16_t latest) const {
    return this->fail_kind == FAIL_ROLLBACK && latest != 0 && this->failed_version == latest &&
           this->installed != latest;
  }

  void request(FwSink &sink, const char *name, bool on, const char *why) {
    if (this->requested != on)
      log(LOG_I, "%s: firmware update %s (%s)", name, on ? "requested" : "stopped", why);
    this->requested = on;
    if (on) {
      this->progress = 0;
      this->reboot_wait = false;
    }
    sink.fw_wanted(on);
  }

  /// Every check-in of this node. first = first check-in since the restart / pairing. has / latest = embedded
  /// release. Stores the state (sink.fw_store()) at the end.
  void on_checkin(FwSink &sink, const char *name, uint16_t fw, uint8_t ota_flags, uint8_t bl, bool first, bool has,
                  uint16_t latest, uint32_t now_ms) {
    const uint8_t prev_ota = this->ota;  // NVS cache after a restart, else the previous check-in
    this->installed = fw;
    this->ota = ota_flags;
    this->bl_ver = bl;
    this->cached = false;
    const bool capable = this->capable();
    const bool trial = (this->ota & OTA_TRIAL) != 0;
    if (this->ota & OTA_ROLLBACK) {
      // the bootloader went back to the previous slot: the new image never confirmed itself
      if (has && latest != this->installed && !(this->failed_version == latest && this->fail_kind == FAIL_ROLLBACK)) {
        log(LOG_E,
            "%s: firmware %u did not confirm itself - node ROLLED BACK to fw %u; %u is not offered again "
            "(Firmware rollback = on)",
            name, latest, this->installed, latest);
        this->failed_version = latest;
        this->fail_kind = FAIL_ROLLBACK;
      } else if (!(prev_ota & OTA_ROLLBACK) || first) {
        log(LOG_W, "%s: node reports a firmware rollback (running fw %u)", name, this->installed);
      }
      this->reboot_wait = false;
      this->trial_wait = false;
      if (this->requested)
        this->request(sink, name, false, "rollback");
    } else {
      if (trial) {
        if (!this->trial_wait)
          log(LOG_I, "%s: firmware %u running a trial boot - the node confirms it itself once this check-in is answered",
              name, this->installed);
        this->trial_wait = true;
      } else if (this->trial_wait || (prev_ota & OTA_TRIAL)) {
        log(LOG_I, "%s: firmware %u confirmed by the node (trial boot finished)", name, this->installed);
        this->trial_wait = false;
      }
      if ((this->requested || this->reboot_wait) && has && this->installed == latest) {
        log(LOG_I, "%s: firmware %u installed%s", name, latest,
            trial ? " (trial boot running; the node confirms itself)" : " and running");
        this->reboot_wait = false;
        this->failures = 0;
        this->request(sink, name, false, "installed");
      }
      if (has && this->installed == latest && this->failed_version != 0) {
        this->failed_version = 0;  // a later attempt succeeded
        this->fail_kind = FAIL_NONE;
      }
    }
    if (this->requested && !capable) {
      log(LOG_W,
          "%s: node fw %04x has no A/B bootloader - install request dropped (flash the factory image once via SWD, "
          "docs/ota.md)",
          name, this->installed);
      this->request(sink, name, false, "no bootloader");
    } else if (this->requested && first) {
      log(LOG_I, "%s: first check-in - queued firmware install %s", name,
          trial ? "waits until the trial boot is confirmed" : "is being offered");
    }
    if (this->auto_update && has && capable && !trial && !(this->ota & OTA_ROLLBACK) && latest > this->installed &&
        this->failed_version != latest && !this->requested && !this->reboot_wait &&
        (int32_t) (now_ms - this->retry_at_ms) >= 0)
      this->request(sink, name, true, "auto_update");
    sink.fw_store();
  }

  /// FW_BLOCK served (progress).
  void on_block(uint32_t offset, uint32_t n, uint32_t len) {
    if (len)
      this->progress = 100.0f * (float) (offset + n) / (float) len;
  }

  /// FW_DONE from the node.
  void on_done(FwSink &sink, const char *name, uint8_t result, uint8_t slot, uint16_t latest, uint32_t now_ms) {
    static const char *const FRES[] = {"stored + verified, node reboots into it", "CRC mismatch", "flash error",
                                       "transfer timeout", "signature/header rejected", "battery too low",
                                       "refused (slot/size/trial/no bootloader)"};
    const char *r = result < 7 ? FRES[result] : "unknown";
    if (result == FWR_OK) {
      log(LOG_I, "%s: FW_DONE slot %c: %s", name, slot ? 'B' : 'A', r);
      this->reboot_wait = true;
      this->progress = 100.0f;
      sink.fw_wanted(false);  // nothing more to send; result seen at the next check-in
    } else if (result == FWR_LOWBAT) {
      log(LOG_W, "%s: FW_DONE: %s - update postponed by 6 h", name, r);
      this->retry_at_ms = now_ms + 6UL * 3600UL * 1000UL;
      this->request(sink, name, false, "battery");
    } else if (result == FWR_REFUSED) {
      log(LOG_W, "%s: FW_DONE: %s", name, r);
      this->retry_at_ms = now_ms + 3600UL * 1000UL;
      this->request(sink, name, false, "refused");
    } else {
      this->failures++;
      log(LOG_W, "%s: FW_DONE: %s (failure %u of 3)", name, r, this->failures);
      if (this->failures >= 3) {
        this->failed_version = latest;
        this->fail_kind = FAIL_ERRORS;
        this->request(sink, name, false, "3 failures");
        sink.fw_store();
      }
    }
  }

  /// Install pressed (update entity) / bwry22_fw_install. seen = node heard since the restart.
  InstallResult install(FwSink &sink, const char *name, bool force, bool seen, bool has, uint16_t latest,
                        uint32_t now_ms) {
    if (!has) {
      log(LOG_W, "%s: no node firmware embedded in this controller build (bwry22: node_firmware:)", name);
      return INSTALL_NO_RELEASE;
    }
    const bool known = seen || this->cached;
    if (known && !this->capable()) {
      log(LOG_W, "%s: node fw %04x has no A/B bootloader - flash the factory image once via SWD (docs/ota.md)", name,
          this->installed);
      return INSTALL_UNSUPPORTED;
    }
    if (known && this->installed == latest && !force) {
      log(LOG_I, "%s: firmware %u already installed", name, latest);
      return INSTALL_CURRENT;
    }
    this->failed_version = 0;
    this->fail_kind = FAIL_NONE;
    this->failures = 0;
    this->retry_at_ms = now_ms;
    // latched: the radio table keeps fw_wanted, the ISR offers at the node's next (first) check-in
    this->request(sink, name, true,
                  seen ? "install pressed" : "install pressed before the node's first check-in - queued until it checks in");
    sink.fw_store();
    return INSTALL_OK;
  }
};

/// Per-display state shared by both fronts: check-in bookkeeping, firmware, NFC write policy, taps. The last
/// readings (battery, temperature, RSSI) belong to the fronts (entities / bridge runtime).
struct NodeCore {
  uint32_t checkins{0};
  uint32_t last_seen_ms{0};
  uint32_t displayed_crc{0};
  bool seen{false};  // heard since the restart / assignment
  FwCore fw;
  bwry22_nfc::Policy nfc;
  bwry22_tap::Tracker tap;

  /// New node / free slot (keeps auto_update and the NFC min write interval).
  void reset() {
    const uint32_t min_s = this->nfc.min_interval_s();
    FwCore f = this->fw;
    *this = NodeCore();
    this->fw = f;
    this->fw.reset();
    this->nfc.set_min_interval_s(min_s);
  }

  /// A check-in (displayed = CRC of the frame on the screen). Returns true for the first one since the restart /
  /// assignment.
  bool on_checkin(uint32_t now_ms, uint32_t displayed) {
    const bool first = !this->seen;
    this->seen = true;
    this->last_seen_ms = now_ms;
    this->checkins++;
    this->displayed_crc = displayed;
    return first;
  }
};

}  // namespace bwry22_core
