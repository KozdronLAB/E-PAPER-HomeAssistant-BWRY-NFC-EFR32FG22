// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Radio event of the shared core (ISR / tx callbacks -> main loop -> front). Plain data, no ESPHome / ESP-IDF
// dependencies, so the bridge front logic can be tested on the host.
#pragma once

#include <cstdint>

#include "bwry22_core.h"

namespace esphome::bwry22 {

/// Event passed from the radio ISR / tx callbacks to the main loop.
struct RadioEvent {
  uint8_t type;      // EventType
  int16_t node_idx;   // -1 = not in the node table
  uint8_t eui[8];    // on-air (little-endian) order
  uint8_t status;    // ReplyStatus
  uint8_t tx_err;
  uint16_t seq;
  uint16_t vbat_mv;
  int16_t temp_cc;
  uint32_t crc;      // CHECKIN: crc displayed by the node; BLOCK/DONE: image crc
  uint32_t offer_crc;  // CHECKIN with action = image: crc of the offered image
  uint16_t fw;
  int8_t dl_rssi;
  uint8_t flags;
  uint16_t interval_s;
  int8_t rssi;
  uint8_t lqi;
  uint8_t action;
  uint8_t led_mask;
  uint16_t led_ms;
  uint16_t new_interval;
  bool led_cleared;  // LED action delivered and no newer LED command was queued meanwhile
  uint16_t offset;   // BLOCK
  uint16_t img_len;  // BLOCK: length of the image being served
  uint8_t n;         // BLOCK bytes served
  uint8_t result;    // DONE / FW_DONE
  int32_t lat_us;    // rx_done -> TX SFD
  // ---- v1.1 (A/B firmware update)
  uint8_t ota;       // CHECKIN byte 18: KZL_OTA_* flags (0 on v1 nodes)
  uint8_t bl_ver;    // CHECKIN byte 19: bootloader version
  uint8_t fw_slot;   // CHECKIN action 3 / FW_DONE: target slot
  uint16_t fw_offer;  // CHECKIN action 3: offered fw_version
  uint32_t fw_offset;  // FW_BLOCK: offset (u32)
  uint32_t fw_len;   // FW_BLOCK / CHECKIN action 3: slot image length
  // ---- v1.2 (NFC record)
  bool nfc_tail;       // CHECKIN >= 28 bytes
  uint8_t nfc_caps;    // CHECKIN byte 20
  uint8_t nfc_state;   // CHECKIN byte 21
  uint32_t ndef_crc;   // CHECKIN bytes 22..25: crc of the tag's blocks 0x01..0x0B (0 = unknown)
  uint8_t tap_count;   // CHECKIN byte 26
  bool is_nfc;         // BLOCK served from the NFC record buffer
  uint8_t nfc_blocks;  // NFC_DONE: blocks written
  uint8_t nfc_detail;  // NFC_DONE: detail
  bool tap_feedback;   // CHECKIN with flags TAP answered with the "NFC tap feedback" LED (not a user LED command)
  int64_t t_rx_us;     // esp_timer time of the reception (radio ISR); 0 = not from the radio (bench_sim)
};

enum EventType : uint8_t {
  EVT_CHECKIN = 1,
  EVT_BLOCK = 2,
  EVT_DONE = 3,
  EVT_FW_BLOCK = 4,
  EVT_FW_DONE = 5,
  EVT_NFC_DONE = 6
};

// KZL v1.1 CHECKIN byte 18 (docs/protocol-v1.md)
static constexpr uint8_t OTA_CAPABLE = bwry22_core::OTA_CAPABLE;
static constexpr uint8_t OTA_SLOT_B = bwry22_core::OTA_SLOT_B;
static constexpr uint8_t OTA_TRIAL = bwry22_core::OTA_TRIAL;
static constexpr uint8_t OTA_ROLLBACK = bwry22_core::OTA_ROLLBACK;
enum ReplyStatus : uint8_t { ST_OK = 0, ST_TX_FAIL, ST_BUSY, ST_NOT_SENT };

// KZL actions in CHECKIN_RSP (docs/protocol-v1.md)
static constexpr uint8_t ACT_NONE = 0;
static constexpr uint8_t ACT_IMAGE = 1;
static constexpr uint8_t ACT_LED = 2;
static constexpr uint8_t ACT_FIRMWARE = 3;  // v1.1
static constexpr uint8_t ACT_NFC = 4;       // v1.2

}  // namespace esphome::bwry22
