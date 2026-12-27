// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// BWRY 2.2 HA controller for ESPHome (ESP32-C6, ESP-IDF). Protocol: docs/protocol-v1.md.
//
// Fast reply path (same design as the hardware-verified controller/ctrl_c6, reply latency ~240 us):
//   1. rx_done callback (802.15.4 driver ISR) validates the frame, looks the node up, snapshots the pending
//      actions and builds the complete reply (CHECKIN_RSP or BLOCK) in a static TX buffer.
//   2. It wakes the highest-priority FreeRTOS task with a direct task notification. transmit() is NOT
//      called from rx_done itself: after the callback returns the driver runs next_operation() ->
//      enable_rx() (rx_when_idle), which overrides a TX_START issued inside the callback.
//   3. The reply task only calls esp_ieee802154_transmit(buf, cca=false); no logging before TX.
//   4. tx_done clears one-shot actions and queues an event; the ESPHome main loop publishes entities.
//
// Node firmware update (protocol v1.1, docs/ota.md): the signed release embedded at build time (flash/rodata)
// is served for the node's INACTIVE slot. The ISR cannot read flash (it may run with the cache disabled), so
// FW_BLOCKs are served from a 2 KiB DRAM window that the reply task slides ahead of the node (double buffer,
// pointer swap under the lock); a request outside the window is not answered (the node retries after 20 ms)
// and triggers a refill. One firmware transfer at a time; the listening priority stays HIGH during it.
#include "bwry22.h"
#include "bwry22_crumb.h"
#include "bwry22_bridge.h"
#include "bwry22_pipeline.h"

#ifdef USE_ESP32

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cinttypes>

#include "esphome/core/application.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/hal.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_rtc_time.h"
#include "esp_system.h"
#include "esp_ieee802154.h"
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#include "esp_netif.h"
#include "ping/ping_sock.h"
#include "lwip/ip_addr.h"
#endif
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
#include "esp_coexist.h"
#endif

namespace esphome::bwry22 {

static const char *const TAG = "bwry22";

// ---------------------------------------------------------------- protocol constants
static constexpr uint8_t KZL_PROTO = 1;
static constexpr uint8_t T_CHECKIN = 0x01;
static constexpr uint8_t T_BLOCK_REQ = 0x02;
static constexpr uint8_t T_DONE = 0x03;
static constexpr uint8_t T_CHECKIN_RSP = 0x81;
static constexpr uint8_t T_BLOCK = 0x82;
static constexpr uint8_t T_FW_BLOCK_REQ = 0x04;  // v1.1
static constexpr uint8_t T_FW_DONE = 0x05;       // v1.1
static constexpr uint8_t T_FW_BLOCK = 0x84;      // v1.1
static constexpr uint8_t FMT_FW_SLOT = 0x80;
static constexpr uint8_t T_NFC_DONE = 0x06;       // v1.2
static constexpr uint8_t FMT_NDEF = 0x40;
static constexpr int CHECKIN_V12_LEN = 28;        // v1.2 CHECKIN with the NFC tail
static constexpr int NFC_DONE_LEN = 11;
static constexpr uint16_t NFC_LEN = (uint16_t) bwry22_nfc::IMG_LEN;
static constexpr uint8_t NFC_CAPS_NEEDED = bwry22_nfc::CAP_TAG | bwry22_nfc::CAP_DYNAMIC;
static constexpr uint16_t FCF_UPLINK = 0xC841;    // data, PAN comp, dst short, src long, v0
static constexpr uint16_t FCF_DOWNLINK = 0x8C41;  // data, PAN comp, dst long, src short, v0
static constexpr uint16_t CTRL_SHORT = 0x0000;
static constexpr int MHR_LEN = 15;                // fcf2 seq1 pan2 dst(2|8) src(8|2)
static constexpr int CHECKIN_LEN = 20;
static constexpr int BLOCK_REQ_LEN = 11;
static constexpr int DONE_LEN = 9;
static constexpr int RSP_LEN = 20;                // Etap 3 extended CHECKIN_RSP
static constexpr int BLOCK_HDR_LEN = 11;
static constexpr int BLOCK_MAX = 90;
static constexpr uint8_t INT_MAX_TRIES = 5;
static constexpr uint16_t FW_IMAGE_MIN = bwry22_core::FW_IMAGE_MIN;
static constexpr uint16_t FW_OTA_MIN = bwry22_core::FW_OTA_MIN;
static constexpr int RSP_FW_LEN = 24;             // v1.1 CHECKIN_RSP with action 3
static constexpr int FW_BLOCK_REQ_LEN = 13;
static constexpr int FW_BLOCK_HDR_LEN = 13;
static constexpr int FW_DONE_LEN = 10;
static constexpr uint32_t FW_WIN = 2048;          // DRAM window per buffer (x2)
static constexpr uint32_t FW_PROGRESS_STEP = 4096;  // FW_BLOCK events to the main loop every 4 KiB
static constexpr uint32_t FW_ACTIVE_TIMEOUT_MS = 30000;
static constexpr int EVT_QUEUE_LEN = 32;
static constexpr uint32_t STATS_PERIOD_MS = 300000;
// Fixed preference key of the slot table (not derived from an entity name: renames must not lose it).
static constexpr uint32_t SLOT_PREF_KEY = bwry22_slots::PREF_KEY;
static constexpr uint32_t DISCOVERED_MAX_AGE_MS = 30UL * 60UL * 1000UL;
static constexpr uint32_t DISCOVERED_REPUBLISH_MS = 60000;
static constexpr size_t HA_STATE_MAX = 250;  // Home Assistant states are limited to 255 characters
static constexpr uint8_t IDENTIFY_LED_MASK = 0x7;  // R+G+B = white
static constexpr uint16_t IDENTIFY_LED_MS = 3000;
static constexpr uint32_t COMMIT_RETRY_MS = 30000;

// ---------------------------------------------------------------- radio state (DRAM, shared with ISR)
struct RadioNode {
  bool used;
  uint8_t eui[8];
  uint8_t led_mask;
  uint16_t led_ms;
  uint32_t led_gen;
  uint16_t desired_interval;  // 0 = don't touch
  uint8_t int_tries;
  bool image_enabled;
  const uint8_t *img;
  uint32_t img_crc;
  uint16_t img_len;
  bool force_offer;
  bool offer_outstanding;     // last reply offered the image and no BLOCK_REQ followed
  uint32_t reported_crc;
  uint16_t reported_interval;
  bool fw_wanted;             // firmware update requested for this node (update entity / auto_update)
  bool fw_offer_outstanding;  // last reply offered firmware and no FW_BLOCK_REQ followed
  uint8_t ota;                // last reported OTA flags
  const uint8_t *nfc_img;      // v1.2: NFC record to offer (176 B, node's radio buffer), nullptr = none
  uint32_t nfc_crc;
  bool nfc_offer_outstanding;  // last reply offered the NFC record and no BLOCK_REQ followed
  uint8_t nfc_cfg;             // tap change: CHECKIN_RSP byte 10 (bwry22_tap::rsp_config), 0 = no NFC entities
  bool tap_feedback;           // "NFC tap feedback": green LED in the reply to a TAP CHECKIN
};

// Node firmware release (both slot images in flash/rodata; never dereferenced in the ISR).
struct FwRelease {
  bool ok;
  uint16_t version;
  const uint8_t *img[2];
  uint32_t len[2];
  uint32_t crc[2];
};
static DRAM_ATTR FwRelease s_fw = {};
static DRAM_ATTR int16_t s_fw_busy_idx = -1;      // node with a firmware transfer in progress
static DRAM_ATTR uint8_t s_fw_buf[2][FW_WIN] __attribute__((aligned(4)));
static DRAM_ATTR int8_t s_win_slot = -1;          // window: slot image, base offset, length, current buffer
static DRAM_ATTR uint32_t s_win_base = 0, s_win_len = 0;
static DRAM_ATTR uint8_t s_win_cur = 0;
static DRAM_ATTR volatile int8_t s_refill_slot = -1;  // refill request ISR -> reply task
static DRAM_ATTR volatile uint32_t s_refill_off = 0;
static volatile uint32_t s_fw_block_reqs, s_fw_misses, s_fw_dones, s_nfc_dones;

static DRAM_ATTR RadioNode s_nodes[BWRY22_RADIO_CAP];
static DRAM_ATTR int s_n_nodes = 0;
static DRAM_ATTR uint16_t s_pan = 0x4B4C;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_evt_q = nullptr;
static TaskHandle_t s_reply_task = nullptr;

// check-in predictions over a software restart (bwry22_sched.h snap_*): RTC memory is not cleared by a reset
static RTC_NOINIT_ATTR bwry22_sched::SnapHeader s_snap_hdr;
static RTC_NOINIT_ATTR bwry22_sched::SnapEntry s_snap[BWRY22_RADIO_CAP];
// crash breadcrumb (bwry22_crumb.h, incident 2026-12-26): survives a panic / watchdog reset, read in setup()
static RTC_NOINIT_ATTR bwry22_crumb::Crumb s_crumb;
static const uint8_t *s_snap_euis[BWRY22_RADIO_CAP];

static DRAM_ATTR uint8_t s_tx_buf[128] __attribute__((aligned(4)));
static volatile bool s_tx_busy = false;
static DRAM_ATTR RadioEvent s_inflight;
static DRAM_ATTR uint32_t s_inflight_led_gen = 0;
static volatile int64_t s_t_rx_us = 0;
static volatile int64_t s_t_tx_sfd_us = 0;

static volatile uint32_t s_rx_frames, s_rx_other, s_checkins, s_block_reqs, s_dones, s_tx_ok, s_tx_fail,
    s_busy_skip, s_q_drops;
static int32_t s_lat_min = INT32_MAX, s_lat_max = 0;
static int64_t s_lat_sum = 0;
static uint32_t s_lat_n = 0;

#define KZL_RD16(p) ((uint16_t) ((p)[0] | ((p)[1] << 8)))
#define KZL_RD32(p) ((uint32_t) (p)[0] | ((uint32_t) (p)[1] << 8) | ((uint32_t) (p)[2] << 16) | ((uint32_t) (p)[3] << 24))
#define KZL_WR16(p, v) \
  do { \
    (p)[0] = (uint8_t) ((v) &0xff); \
    (p)[1] = (uint8_t) ((v) >> 8); \
  } while (0)
#define KZL_WR32(p, v) \
  do { \
    (p)[0] = (uint8_t) ((v) &0xff); \
    (p)[1] = (uint8_t) (((v) >> 8) & 0xff); \
    (p)[2] = (uint8_t) (((v) >> 16) & 0xff); \
    (p)[3] = (uint8_t) (((v) >> 24) & 0xff); \
  } while (0)

static IRAM_ATTR void evt_push_isr(const RadioEvent *e) {
  BaseType_t woken = pdFALSE;
  if (xQueueSendFromISR(s_evt_q, e, &woken) != pdTRUE)
    s_q_drops++;
  if (woken && xPortInIsrContext())
    portYIELD_FROM_ISR();
}

/// Caller holds s_lock.
static IRAM_ATTR int node_find_locked(const uint8_t *eui) {
  for (int i = 0; i < s_n_nodes; i++) {
    if (s_nodes[i].used && memcmp(s_nodes[i].eui, eui, 8) == 0)
      return i;
  }
  return -1;
}

/// Fill the downlink MAC header for @p eui, return pointer to the payload.
static IRAM_ATTR uint8_t *build_mhr(uint8_t payload_len, uint8_t mac_seq, const uint8_t *eui) {
  uint8_t *b = s_tx_buf;
  b[0] = (uint8_t) (MHR_LEN + payload_len + 2);  // PHR: MHR + payload + FCS
  uint8_t *d = &b[1];
  KZL_WR16(&d[0], FCF_DOWNLINK);
  d[2] = mac_seq;
  KZL_WR16(&d[3], s_pan);
  memcpy(&d[5], eui, 8);
  KZL_WR16(&d[13], CTRL_SHORT);
  return &d[MHR_LEN];
}

static IRAM_ATTR void kick_reply(const RadioEvent *e, uint32_t led_gen, int64_t now) {
  s_inflight = *e;
  s_inflight_led_gen = led_gen;
  s_t_rx_us = now;
  s_t_tx_sfd_us = 0;
  s_tx_busy = true;
  BaseType_t woken = pdFALSE;
  vTaskNotifyGiveFromISR(s_reply_task, &woken);
  if (woken && xPortInIsrContext())
    portYIELD_FROM_ISR();
}

static IRAM_ATTR void handle_checkin(RadioEvent *e, uint8_t mac_seq, int64_t now) {
  s_checkins++;
  uint32_t img_crc = 0;
  uint16_t img_len = 0;
  uint8_t fmt = 0;
  uint32_t led_gen = 0;
  bool fw = false;
  uint8_t nfc_cfg = 0;
  const bool tap = (e->flags & bwry22_tap::FLAG_TAP) != 0;

  portENTER_CRITICAL_SAFE(&s_lock);
  int idx = node_find_locked(e->eui);
  if (idx >= 0) {
    RadioNode *t = &s_nodes[idx];
    t->reported_crc = e->crc;
    t->reported_interval = e->interval_s;
    t->ota = e->ota;
    // v1.1 firmware: only OTA-capable nodes (fw >= 3, bootloader present), not on a trial boot / right after a
    // rollback, one transfer at a time; alternate with other actions if the last offer was not taken up
    fw = t->fw_wanted && s_fw.ok && e->fw >= FW_OTA_MIN && (e->ota & OTA_CAPABLE) &&
         !(e->ota & (OTA_TRIAL | OTA_ROLLBACK)) && e->fw != s_fw.version && (s_fw_busy_idx < 0 || s_fw_busy_idx == idx);
    if (fw && t->fw_offer_outstanding) {
      fw = false;
      t->fw_offer_outstanding = false;
    }
    bool img = t->image_enabled && e->fw >= FW_IMAGE_MIN && t->img != nullptr && t->img_crc != 0 &&
               (t->reported_crc != t->img_crc || t->force_offer);
    bool led = t->led_mask != 0 && t->led_ms != 0;
    // Image has priority over LED (protocol), but a node that ignored the last offer (older firmware,
    // no BLOCK_REQ) must not starve the LED: give the LED this slot, offer the image again next time.
    if (img && led && t->offer_outstanding)
      img = false;
    // v1.2 NFC record: only to a node that reports the NFC tail with tag + dynamic record support and a known
    // tag crc that differs from the record (the main loop publishes it only when its write policy allows)
    // never on a TAP CHECKIN: the phone is still in the field, the display would refuse the write (RF field)
    bool nfc = !tap && e->nfc_tail && (e->nfc_caps & NFC_CAPS_NEEDED) == NFC_CAPS_NEEDED && t->nfc_img != nullptr &&
               t->nfc_crc != 0 && e->ndef_crc != 0 && e->ndef_crc != t->nfc_crc;
    if (nfc && led && t->nfc_offer_outstanding)
      nfc = false;  // same no-starvation rule as for images
    if (fw) {
      const uint8_t slot = (e->ota & OTA_SLOT_B) ? 0 : 1;  // the node's inactive slot
      e->action = ACT_FIRMWARE;
      e->fw_slot = slot;
      e->fw_offer = s_fw.version;
      e->fw_len = s_fw.len[slot];
      img_crc = s_fw.crc[slot];
    } else if (img) {
      e->action = ACT_IMAGE;
      img_crc = t->img_crc;
      img_len = t->img_len;
    } else if (nfc) {
      e->action = ACT_NFC;
      img_crc = t->nfc_crc;
      img_len = NFC_LEN;
      fmt = FMT_NDEF;
    } else if (led) {
      e->action = ACT_LED;
      e->led_mask = t->led_mask;
      e->led_ms = t->led_ms;
    } else if (tap && t->tap_feedback) {  // tap change: short confirmation, nothing else pending
      e->action = ACT_LED;
      e->led_mask = bwry22_tap::FEEDBACK_LED_MASK;
      e->led_ms = bwry22_tap::FEEDBACK_LED_MS;
      e->tap_feedback = true;
    }
    nfc_cfg = t->nfc_cfg;
    if (t->desired_interval != 0 && t->desired_interval != e->interval_s && t->int_tries < INT_MAX_TRIES)
      e->new_interval = t->desired_interval;
    led_gen = t->led_gen;
  }
  portEXIT_CRITICAL_SAFE(&s_lock);
  e->node_idx = (int16_t) idx;

  if (s_tx_busy) {
    s_busy_skip++;
    e->status = ST_BUSY;
    evt_push_isr(e);
    return;
  }
  // Unknown nodes still get a plain reply (no action) so they see a controller.
  uint8_t *p = build_mhr(fw ? RSP_FW_LEN : RSP_LEN, mac_seq, e->eui);
  p[0] = KZL_PROTO;
  p[1] = T_CHECKIN_RSP;
  KZL_WR16(&p[2], e->seq);
  p[4] = e->action;
  p[5] = e->led_mask;
  KZL_WR16(&p[6], e->led_ms);
  KZL_WR16(&p[8], e->new_interval);
  p[10] = nfc_cfg;  // tap change: NFC config (0 = none; older displays ignore the byte)
  p[11] = 0;
  KZL_WR32(&p[12], img_crc);
  if (fw) {  // v1.1: fw_version, format 0x80, target slot, u32 slot image length
    KZL_WR16(&p[16], e->fw_offer);
    p[18] = FMT_FW_SLOT;
    p[19] = e->fw_slot;
    KZL_WR32(&p[20], e->fw_len);
  } else {
    KZL_WR16(&p[16], img_len);
    p[18] = fmt;  // format: raw 2 bpp (image) / 0x40 NDEF image (NFC record)
    p[19] = 0;
  }
  e->offset = 0;
  e->img_len = img_len;
  e->offer_crc = img_crc;
  e->status = ST_OK;
  kick_reply(e, led_gen, now);
}

static IRAM_ATTR void handle_block_req(RadioEvent *e, uint8_t mac_seq, uint8_t max_len, int64_t now) {
  s_block_reqs++;
  if (s_tx_busy) {
    s_busy_skip++;
    return;  // node retries the block
  }
  uint8_t *p = build_mhr(BLOCK_HDR_LEN, mac_seq, e->eui);  // length fixed up below
  uint8_t n = 0;
  uint32_t crc = 0;
  portENTER_CRITICAL_SAFE(&s_lock);
  int idx = node_find_locked(e->eui);
  if (idx >= 0) {
    RadioNode *t = &s_nodes[idx];
    if (t->nfc_img != nullptr && t->nfc_crc != 0 && t->nfc_crc == e->crc) {  // v1.2 NFC record transfer
      t->nfc_offer_outstanding = false;
      e->is_nfc = true;
      e->img_len = NFC_LEN;
      if (e->offset < NFC_LEN) {
        uint16_t left = NFC_LEN - e->offset;
        n = max_len;
        if (n > BLOCK_MAX)
          n = BLOCK_MAX;
        if (n > left)
          n = (uint8_t) left;
        crc = t->nfc_crc;
        memcpy(&p[BLOCK_HDR_LEN], t->nfc_img + e->offset, n);
      }
    } else {
    t->offer_outstanding = false;
    e->img_len = t->img_len;
    if (t->img != nullptr && t->img_crc != 0 && t->img_crc == e->crc && e->offset < t->img_len) {
      uint16_t left = t->img_len - e->offset;
      n = max_len;
      if (n > BLOCK_MAX)
        n = BLOCK_MAX;
      if (n > left)
        n = (uint8_t) left;
      crc = t->img_crc;
      memcpy(&p[BLOCK_HDR_LEN], t->img + e->offset, n);
    }
    }
  }
  portEXIT_CRITICAL_SAFE(&s_lock);
  e->node_idx = (int16_t) idx;
  s_tx_buf[0] = (uint8_t) (MHR_LEN + BLOCK_HDR_LEN + n + 2);
  p[0] = KZL_PROTO;
  p[1] = T_BLOCK;
  KZL_WR16(&p[2], e->seq);
  KZL_WR32(&p[4], crc);  // crc 0 + n 0 = image no longer available -> node aborts
  KZL_WR16(&p[8], e->offset);
  p[10] = n;
  e->n = n;
  e->status = ST_OK;
  kick_reply(e, 0, now);
}

/// Caller holds s_lock.
static IRAM_ATTR void fw_request_refill_locked(int8_t slot, uint32_t off) {
  s_refill_slot = slot;
  s_refill_off = off;
}

static IRAM_ATTR void handle_fw_block_req(RadioEvent *e, uint8_t mac_seq, uint8_t max_len, int64_t now) {
  s_fw_block_reqs++;
  if (s_tx_busy) {
    s_busy_skip++;
    return;  // node retries the block
  }
  uint8_t *p = build_mhr(FW_BLOCK_HDR_LEN, mac_seq, e->eui);  // length fixed up below
  uint8_t n = 0;
  uint32_t crc = 0;
  bool miss = false;
  portENTER_CRITICAL_SAFE(&s_lock);
  int idx = node_find_locked(e->eui);
  if (idx >= 0) {
    RadioNode *t = &s_nodes[idx];
    t->fw_offer_outstanding = false;
    int slot = -1;
    if (s_fw.ok && e->crc != 0)
      slot = e->crc == s_fw.crc[0] ? 0 : e->crc == s_fw.crc[1] ? 1 : -1;
    if (slot >= 0 && t->fw_wanted && e->fw_offset < s_fw.len[slot] && (s_fw_busy_idx < 0 || s_fw_busy_idx == idx)) {
      e->fw_slot = (uint8_t) slot;
      e->fw_len = s_fw.len[slot];
      s_fw_busy_idx = (int16_t) idx;
      if (s_win_slot == slot && e->fw_offset >= s_win_base && e->fw_offset < s_win_base + s_win_len) {
        uint32_t avail = s_win_base + s_win_len - e->fw_offset;  // may return fewer bytes (protocol)
        uint32_t k = max_len;
        if (k > (uint32_t) BLOCK_MAX)
          k = BLOCK_MAX;
        if (k > avail)
          k = avail;
        n = (uint8_t) k;
        crc = e->crc;
        memcpy(&p[FW_BLOCK_HDR_LEN], &s_fw_buf[s_win_cur][e->fw_offset - s_win_base], n);
        const uint32_t next = e->fw_offset + n;
        // slide the window ahead once the node is in its second half
        if (next > s_win_base + FW_WIN / 2 && s_win_base + s_win_len < s_fw.len[slot] && s_refill_slot < 0)
          fw_request_refill_locked((int8_t) slot, next);
      } else {
        miss = true;
        fw_request_refill_locked((int8_t) slot, e->fw_offset);
      }
    }
  }
  portEXIT_CRITICAL_SAFE(&s_lock);
  e->node_idx = (int16_t) idx;
  if (miss) {  // no reply: the reply task loads the window, the node asks again in 20 ms
    s_fw_misses++;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_reply_task, &woken);
    if (woken && xPortInIsrContext())
      portYIELD_FROM_ISR();
    return;
  }
  s_tx_buf[0] = (uint8_t) (MHR_LEN + FW_BLOCK_HDR_LEN + n + 2);
  p[0] = KZL_PROTO;
  p[1] = T_FW_BLOCK;
  KZL_WR16(&p[2], e->seq);
  KZL_WR32(&p[4], crc);  // crc 0 + n 0 = firmware no longer offered -> node aborts
  KZL_WR32(&p[8], e->fw_offset);
  p[12] = n;
  e->n = n;
  e->status = ST_OK;
  kick_reply(e, 0, now);
}

static IRAM_ATTR void cb_rx_done(uint8_t *frame, esp_ieee802154_frame_info_t *info) {
  int64_t now = esp_timer_get_time();
  s_rx_frames++;
  const uint8_t len = frame[0] & 0x7f;
  const uint8_t *m = &frame[1];
  const int mac_len = (int) len - 2;  // FCS slot holds RSSI/LQI
  if (mac_len < MHR_LEN + 2 || KZL_RD16(m) != FCF_UPLINK || KZL_RD16(&m[3]) != s_pan ||
      (KZL_RD16(&m[5]) != CTRL_SHORT && KZL_RD16(&m[5]) != 0xFFFF)) {
    s_rx_other++;
    esp_ieee802154_receive_handle_done(frame);
    return;
  }
  const uint8_t *pl = &m[MHR_LEN];
  const int pl_len = mac_len - MHR_LEN;
  const uint8_t type = pl[1];
  if (pl[0] != KZL_PROTO || (type == T_CHECKIN && pl_len < CHECKIN_LEN) ||
      (type == T_BLOCK_REQ && pl_len < BLOCK_REQ_LEN) || (type == T_DONE && pl_len < DONE_LEN) ||
      (type == T_FW_BLOCK_REQ && pl_len < FW_BLOCK_REQ_LEN) || (type == T_FW_DONE && pl_len < FW_DONE_LEN) ||
      (type == T_NFC_DONE && pl_len < NFC_DONE_LEN) ||
      (type != T_CHECKIN && type != T_BLOCK_REQ && type != T_DONE && type != T_FW_BLOCK_REQ && type != T_FW_DONE &&
       type != T_NFC_DONE)) {
    s_rx_other++;
    esp_ieee802154_receive_handle_done(frame);
    return;
  }

  RadioEvent e;
  memset(&e, 0, sizeof(e));
  memcpy(e.eui, &m[7], 8);
  e.node_idx = -1;
  e.t_rx_us = now;  // the scheduler learns check-in times from the ISR time stamp, not from the loop
  e.seq = KZL_RD16(&pl[2]);
  e.rssi = info->rssi;
  e.lqi = info->lqi;
  e.lat_us = -1;
  const uint8_t mac_seq = m[2];
  uint8_t max_len = 0;
  switch (type) {
    case T_CHECKIN:
      e.type = EVT_CHECKIN;
      e.vbat_mv = KZL_RD16(&pl[4]);
      e.temp_cc = (int16_t) KZL_RD16(&pl[6]);
      e.crc = KZL_RD32(&pl[8]);
      e.fw = KZL_RD16(&pl[12]);
      e.dl_rssi = (int8_t) pl[14];
      e.flags = pl[15];
      e.interval_s = KZL_RD16(&pl[16]);
      e.ota = pl[18];  // v1: reserved = 0
      e.bl_ver = pl[19];
      if (pl_len >= CHECKIN_V12_LEN) {  // v1.2 NFC tail
        e.nfc_tail = true;
        e.nfc_caps = pl[20];
        e.nfc_state = pl[21];
        e.ndef_crc = KZL_RD32(&pl[22]);
        e.tap_count = pl[26];
      }
      break;
    case T_NFC_DONE:
      e.type = EVT_NFC_DONE;
      e.crc = KZL_RD32(&pl[4]);
      e.result = pl[8];
      e.nfc_blocks = pl[9];
      e.nfc_detail = pl[10];
      break;
    case T_FW_BLOCK_REQ:
      e.type = EVT_FW_BLOCK;
      e.crc = KZL_RD32(&pl[4]);
      e.fw_offset = KZL_RD32(&pl[8]);
      max_len = pl[12];
      break;
    case T_FW_DONE:
      e.type = EVT_FW_DONE;
      e.crc = KZL_RD32(&pl[4]);
      e.result = pl[8];
      e.fw_slot = pl[9];
      break;
    case T_BLOCK_REQ:
      e.type = EVT_BLOCK;
      e.crc = KZL_RD32(&pl[4]);
      e.offset = KZL_RD16(&pl[8]);
      max_len = pl[10];
      break;
    default:  // T_DONE
      e.type = EVT_DONE;
      e.crc = KZL_RD32(&pl[4]);
      e.result = pl[8];
      break;
  }
  esp_ieee802154_receive_handle_done(frame);  // frame buffer no longer used

  if (type == T_CHECKIN) {
    handle_checkin(&e, mac_seq, now);
  } else if (type == T_BLOCK_REQ) {
    handle_block_req(&e, mac_seq, max_len, now);
  } else if (type == T_FW_BLOCK_REQ) {
    handle_fw_block_req(&e, mac_seq, max_len, now);
  } else if (type == T_NFC_DONE) {
    s_nfc_dones++;
    portENTER_CRITICAL_SAFE(&s_lock);
    e.node_idx = (int16_t) node_find_locked(e.eui);
    portEXIT_CRITICAL_SAFE(&s_lock);
    evt_push_isr(&e);
  } else if (type == T_FW_DONE) {
    s_fw_dones++;
    portENTER_CRITICAL_SAFE(&s_lock);
    e.node_idx = (int16_t) node_find_locked(e.eui);
    if (e.node_idx >= 0 && s_fw_busy_idx == e.node_idx)
      s_fw_busy_idx = -1;
    portEXIT_CRITICAL_SAFE(&s_lock);
    evt_push_isr(&e);
  } else {
    s_dones++;
    portENTER_CRITICAL_SAFE(&s_lock);
    e.node_idx = (int16_t) node_find_locked(e.eui);
    portEXIT_CRITICAL_SAFE(&s_lock);
    evt_push_isr(&e);
  }
}

static IRAM_ATTR void cb_tx_sfd_done(uint8_t *frame) {
  if (frame == s_tx_buf)
    s_t_tx_sfd_us = esp_timer_get_time();
}

static IRAM_ATTR void finish_inflight(bool ok, uint8_t err) {
  RadioEvent *e = &s_inflight;
  if (ok) {
    s_tx_ok++;
    if (s_t_tx_sfd_us)
      e->lat_us = (int32_t) (s_t_tx_sfd_us - s_t_rx_us);
    if (e->node_idx >= 0 && e->type == EVT_CHECKIN) {
      portENTER_CRITICAL_SAFE(&s_lock);
      RadioNode *t = &s_nodes[e->node_idx];
      if (e->action == ACT_LED && !e->tap_feedback && t->led_gen == s_inflight_led_gen) {
        t->led_mask = 0;  // one-shot: delivered
        t->led_ms = 0;
        e->led_cleared = true;
      }
      if (e->action == ACT_IMAGE) {
        t->offer_outstanding = true;
        t->force_offer = false;
      }
      if (e->action == ACT_NFC)
        t->nfc_offer_outstanding = true;
      if (e->action == ACT_FIRMWARE) {
        t->fw_offer_outstanding = true;
        s_fw_busy_idx = e->node_idx;  // reserve: no other node is offered firmware until FW_DONE / stall
        // preload the window at offset 0 of the offered slot image (reply task, right after this TX)
        if (!(s_win_slot == (int8_t) e->fw_slot && s_win_base == 0))
          fw_request_refill_locked((int8_t) e->fw_slot, 0);
      }
      if (e->new_interval != 0 && t->desired_interval == e->new_interval && t->int_tries < 255)
        t->int_tries++;
      portEXIT_CRITICAL_SAFE(&s_lock);
    }
  } else {
    s_tx_fail++;
    e->status = ST_TX_FAIL;
    e->tx_err = err;
  }
  s_tx_busy = false;
  // BLOCK: only report first / last / abort / failures to keep the queue small (~62 blocks per image)
  if (e->type == EVT_FW_BLOCK) {  // firmware: also every 4 KiB (progress + scheduler keep-alive)
    const uint32_t end = e->fw_offset + e->n;
    if (!ok || e->fw_offset == 0 || e->n == 0 || end >= e->fw_len ||
        e->fw_offset / FW_PROGRESS_STEP != end / FW_PROGRESS_STEP)
      evt_push_isr(e);
  } else if (e->type != EVT_BLOCK || !ok || e->offset == 0 || e->n == 0 ||
             (uint32_t) e->offset + e->n >= e->img_len) {
    evt_push_isr(e);
  }
}

static IRAM_ATTR void cb_tx_done(const uint8_t *frame, const uint8_t *ack, esp_ieee802154_frame_info_t *ack_info) {
  if (ack)
    esp_ieee802154_receive_handle_done(ack);
  if (frame == s_tx_buf && s_tx_busy)
    finish_inflight(true, 0);
}

static IRAM_ATTR void cb_tx_failed(const uint8_t *frame, esp_ieee802154_tx_error_t err) {
  if (frame == s_tx_buf && s_tx_busy)
    finish_inflight(false, (uint8_t) err);
}

#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
// ESP-IDF applies ONE coex priority ("txrx") to both TX and RX scenes. Listening must stay low so Wi-Fi
// keeps the shared RF front-end (with it high the station associated but received nothing: 0/8 gateway
// pings). Replies are raised to s_coex_tx for the duration of the transmission only.
static volatile ieee802154_coex_event_t s_coex_listen = IEEE802154_LOW;
static ieee802154_coex_event_t s_coex_base = IEEE802154_LOW;  // configured listening priority
static ieee802154_coex_event_t s_coex_tx = IEEE802154_HIGH;
static ieee802154_coex_event_t s_coex_hunt = IEEE802154_MIDDLE;  // hunt windows (Wi-Fi may preempt them)
// reply TX priority: s_coex_tx inside a HIGH run or while the HIGH budget has room, else the hunt level
// (bwry22_sched.h Planner::reply_room(); set by the loop)
static volatile ieee802154_coex_event_t s_coex_reply = IEEE802154_HIGH;
extern "C" void bwry22_coex_pti_set(int event);  // bwry22_coex.c
// Store the priority for the next TX/RX scene AND push it to the arbiter now (the driver does not
// re-apply it while it stays in RX).
static void coex_set_txrx(ieee802154_coex_event_t ev) {
  esp_ieee802154_coex_config_t cfg = esp_ieee802154_get_coex_config();
  cfg.txrx = ev;
  esp_ieee802154_set_coex_config(cfg);
  bwry22_coex_pti_set((int) ev);
}
// stall guard (controller-bridge-mode group 10): while another component blocks the ESPHome loop (synchronous HTTP
// download, ...), a 5 ms esp_timer switches the armed window edges (bwry22_sched::StallGuard). Shared state under
// s_stall_lock: the loop arms it every tick and collects the realised runs, the timer task steps it.
static bwry22_sched::StallGuard s_stall;
static portMUX_TYPE s_stall_lock = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_stall_timer = nullptr;
static volatile ieee802154_coex_event_t s_stall_idle = IEEE802154_LOW;  // the loop's level outside HIGH
static void apply_listen_prio(ieee802154_coex_event_t ev);
// Kept minimal (incident 2026-12-26, design decision 2026-12-26): no logging, no allocation, no radio driver calls
// (no RX restart: esp_ieee802154_sleep() can run the driver's RX-done callback synchronously in this task), only
// the coexistence priority. A reply in flight is left alone (reply_task restores s_coex_listen after the TX).
static void stall_timer_cb(void *) {
  if (s_tx_busy)
    return;
  s_crumb.in_timer = 1;
  const int64_t now = esp_timer_get_time();
  portENTER_CRITICAL(&s_stall_lock);
  const int lv = s_stall.step(now);
  portEXIT_CRITICAL(&s_stall_lock);
  if (lv >= 0) {  // < 0: the loop is alive and switches the level itself
    const ieee802154_coex_event_t ev = lv ? IEEE802154_HIGH : s_stall_idle;
    s_coex_reply = lv ? s_coex_tx : s_coex_hunt;  // outside the windows replies at the hunt level (budget unknown)
    if (s_coex_listen != ev && !s_tx_busy) {
      s_coex_listen = ev;
      coex_set_txrx(ev);
    }
  }
  s_crumb.in_timer = 0;
}

#endif

/// Reply-task context: load the firmware window requested by the ISR into the buffer the ISR is not using,
/// then swap. Reading the release from flash is fine here (task context).
static void fw_refill() {
  portENTER_CRITICAL(&s_lock);
  const int8_t slot = s_refill_slot;
  const uint32_t off = s_refill_off;
  s_refill_slot = -1;
  portEXIT_CRITICAL(&s_lock);
  if (slot < 0 || slot > 1 || !s_fw.ok || off >= s_fw.len[slot])
    return;
  const uint8_t nxt = s_win_cur ^ 1;  // only this task changes s_win_cur
  uint32_t len = s_fw.len[slot] - off;
  if (len > FW_WIN)
    len = FW_WIN;
  memcpy(s_fw_buf[nxt], s_fw.img[slot] + off, len);
  portENTER_CRITICAL(&s_lock);
  s_win_slot = slot;
  s_win_base = off;
  s_win_len = len;
  s_win_cur = nxt;
  portEXIT_CRITICAL(&s_lock);
}

static void reply_task(void *arg) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (!s_tx_busy) {
      fw_refill();  // woken by a firmware window miss
      continue;
    }
    s_crumb.in_reply = 1;
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
    coex_set_txrx(s_coex_reply);
#endif
    // No CCA: the node's RX window is short and the channel was just used by it.
    // A refused TX is normally reported synchronously through cb_tx_failed.
    if (esp_ieee802154_transmit(s_tx_buf, false) != ESP_OK && s_tx_busy)
      finish_inflight(false, (uint8_t) ESP_IEEE802154_TX_ERR_ABORT);
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
    // wait for the frame to leave (longest reply ~4 ms on air), then drop back to the listening priority;
    // the driver already re-entered RX with the high priority; coex_set_txrx() pushes the low one.
    const int64_t t0 = esp_timer_get_time();
    while (s_tx_busy && esp_timer_get_time() - t0 < 10000)
      vTaskDelay(1);
    // an image offer / block was just sent: the node answers within milliseconds, keep listening high
    // (the scheduler in loop() keeps it high until DONE)
    if (s_inflight.type == EVT_BLOCK || s_inflight.type == EVT_FW_BLOCK ||
        (s_inflight.type == EVT_CHECKIN &&
         (s_inflight.action == ACT_IMAGE || s_inflight.action == ACT_FIRMWARE || s_inflight.action == ACT_NFC)))
      s_coex_listen = IEEE802154_HIGH;
    coex_set_txrx(s_coex_listen);
#endif
    s_crumb.in_reply = 0;
    fw_refill();  // after the TX: slide / preload the firmware window if the ISR asked for it
  }
}

// shared core (bwry22_core.h) log lines -> ESPHome logger, same tag as the component
static void core_log(int level, const char *fmt, va_list args) {
  const int lv = level >= bwry22_core::LOG_D ? ESPHOME_LOG_LEVEL_DEBUG : level;
  if (lv > ESPHOME_LOG_LEVEL)
    return;
  esp_log_vprintf_(lv, TAG, __LINE__, fmt, args);
}
static const bool s_core_log_installed = (bwry22_core::log_fn() = core_log, true);

static const char *tx_err_str(uint8_t err) {
  switch (err) {
    case ESP_IEEE802154_TX_ERR_CCA_BUSY:
      return "cca_busy";
    case ESP_IEEE802154_TX_ERR_ABORT:
      return "abort";
    case ESP_IEEE802154_TX_ERR_NO_ACK:
      return "no_ack";
    case ESP_IEEE802154_TX_ERR_INVALID_ACK:
      return "invalid_ack";
    case ESP_IEEE802154_TX_ERR_COEXIST:
      return "coex";
    case ESP_IEEE802154_TX_ERR_SECURITY:
      return "security";
    default:
      return "err";
  }
}

// ================================================================ controller
void Bwry22Controller::register_node(Bwry22Node *node) {
  if (this->n_nodes_ >= bwry22_slots::MAX_SLOTS || this->n_nodes_ >= BWRY22_RADIO_CAP) {
    ESP_LOGE(TAG, "Too many nodes (max %d)", bwry22_slots::MAX_SLOTS);
    return;
  }
  int idx = this->n_nodes_++;
  this->nodes_[idx] = node;
  node->set_index(idx);
  // slot stays unused for the radio until load_slots() / pairing assigns an EUI
  portENTER_CRITICAL(&s_lock);
  memset(&s_nodes[idx], 0, sizeof(RadioNode));
  s_n_nodes = this->n_nodes_;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::queue_led(int idx, uint8_t mask, uint16_t ms) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].led_mask = mask;
  s_nodes[idx].led_ms = mask ? ms : 0;
  s_nodes[idx].led_gen++;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::set_interval(int idx, uint16_t seconds) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  this->sched_[idx].hint_interval = seconds;  // hunt cycle for a node not heard yet (bwry22_sched.h)
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].desired_interval = seconds;
  s_nodes[idx].int_tries = 0;
  portEXIT_CRITICAL(&s_lock);
}

#ifdef USE_BWRY22_CONTENT
int64_t Bwry22Controller::content_next_in_ms(int idx) const {
  if (idx < 0 || idx >= this->n_nodes_ || idx >= BWRY22_RADIO_CAP)
    return -1;
  const bwry22_sched::NodeSched &s = this->sched_[idx];  // loop context, like the scheduler itself
  if (!bwry22_sched::predicting(s))
    return -1;
  const int64_t d = s.next_us - esp_timer_get_time();
  return d <= 0 ? 0 : d / 1000;
}
#endif

void Bwry22Controller::publish_image(int idx, const uint8_t *frame, uint32_t crc, uint16_t len) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].img = frame;
  s_nodes[idx].img_crc = crc;
  s_nodes[idx].img_len = len;
  s_nodes[idx].offer_outstanding = false;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::force_offer(int idx) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].force_offer = true;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::set_image_enabled(int idx, bool en) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].image_enabled = en;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::publish_nfc(int idx, uint8_t *dst, const uint8_t *img, uint32_t crc) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);  // withdraw first: the ISR never sees a half-copied buffer
  s_nodes[idx].nfc_img = nullptr;
  s_nodes[idx].nfc_crc = 0;
  s_nodes[idx].nfc_offer_outstanding = false;
  portEXIT_CRITICAL(&s_lock);
  if (dst == nullptr || img == nullptr || crc == 0)
    return;
  if (dst != img)  // bridge front: the record buffer is the radio buffer
    memcpy(dst, img, NFC_LEN);
  portENTER_CRITICAL(&s_lock);
  if (s_nodes[idx].used) {
    s_nodes[idx].nfc_img = dst;
    s_nodes[idx].nfc_crc = crc;
  }
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::set_tap_config(int idx, uint8_t cfg, bool feedback) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].nfc_cfg = cfg;
  s_nodes[idx].tap_feedback = feedback;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::set_node_firmware(uint16_t version, const uint8_t *img_a, uint32_t len_a, uint32_t crc_a,
                                         const uint8_t *img_b, uint32_t len_b, uint32_t crc_b) {
  portENTER_CRITICAL(&s_lock);
  s_fw.version = version;
  s_fw.img[0] = img_a;
  s_fw.len[0] = len_a;
  s_fw.crc[0] = crc_a;
  s_fw.img[1] = img_b;
  s_fw.len[1] = len_b;
  s_fw.crc[1] = crc_b;
  s_fw.ok = img_a != nullptr && img_b != nullptr && len_a > 0 && len_b > 0;
  portEXIT_CRITICAL(&s_lock);
}

bool Bwry22Controller::has_node_firmware() const { return s_fw.ok; }
uint16_t Bwry22Controller::node_firmware_version() const { return s_fw.ok ? s_fw.version : 0; }
uint32_t Bwry22Controller::node_firmware_len(int slot) const { return s_fw.ok && slot >= 0 && slot < 2 ? s_fw.len[slot] : 0; }

void Bwry22Controller::set_fw_wanted(int idx, bool on) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  s_nodes[idx].fw_wanted = on && s_fw.ok;
  s_nodes[idx].fw_offer_outstanding = false;
  if (!on && s_fw_busy_idx == idx)
    s_fw_busy_idx = -1;
  portEXIT_CRITICAL(&s_lock);
}

// Single firmware transfer at a time: forget a node that stopped asking for blocks (left / reset).
void Bwry22Controller::fw_service_() {
  if (s_fw_busy_idx < 0)
    return;
  if (this->fw_active_idx_ != s_fw_busy_idx) {
    this->fw_active_idx_ = s_fw_busy_idx;
    this->fw_active_ms_ = millis();
  }
  if (millis() - this->fw_active_ms_ > FW_ACTIVE_TIMEOUT_MS) {
    ESP_LOGW(TAG, "firmware transfer to node %d stalled - released", this->fw_active_idx_);
    portENTER_CRITICAL(&s_lock);
    s_fw_busy_idx = -1;
    portEXIT_CRITICAL(&s_lock);
    this->fw_active_idx_ = -1;
  }
}

bool Bwry22Controller::radio_init_() {
  s_pan = this->pan_id_;
  s_evt_q = xQueueCreate(EVT_QUEUE_LEN, sizeof(RadioEvent));
  if (s_evt_q == nullptr)
    return false;
  // Reply task must exist before the radio can deliver frames.
  if (xTaskCreate(reply_task, "kzl_reply", 2560, nullptr, configMAX_PRIORITIES - 1, &s_reply_task) != pdPASS)
    return false;

  esp_ieee802154_event_cb_list_t cbs = {};
  cbs.rx_done_cb = cb_rx_done;
  cbs.tx_done_cb = cb_tx_done;
  cbs.tx_failed_cb = cb_tx_failed;
  cbs.tx_sfd_done_cb = cb_tx_sfd_done;
  esp_err_t err = esp_ieee802154_event_callback_list_register(cbs);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "callback register failed: %s", esp_err_to_name(err));
    return false;
  }

  uint8_t ext[8] = {0};
  esp_read_mac(ext, ESP_MAC_IEEE802154);
  uint8_t ext_le[8];
  for (int i = 0; i < 8; i++)
    ext_le[i] = ext[7 - i];

#define KZL_CHECK(x) \
  do { \
    esp_err_t _e = (x); \
    if (_e != ESP_OK) { \
      ESP_LOGE(TAG, "%s failed: %s", #x, esp_err_to_name(_e)); \
      return false; \
    } \
  } while (0)

  KZL_CHECK(esp_ieee802154_enable());
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
  // Wi-Fi and 802.15.4 share the C6 RF front-end; the software coexistence arbiter time-slices it.
  err = esp_coex_wifi_i154_enable();
  if (err != ESP_OK)
    ESP_LOGW(TAG, "esp_coex_wifi_i154_enable: %s", esp_err_to_name(err));
  s_coex_listen = (ieee802154_coex_event_t) this->coex_rx_prio_;
  s_coex_base = s_coex_listen;
  s_coex_tx = (ieee802154_coex_event_t) this->coex_txrx_prio_;
  s_coex_reply = s_coex_tx;
  // hunt level: the configured hunt priority, never below the base listening priority (lower value = higher)
  s_coex_hunt = (ieee802154_coex_event_t) (this->coex_hunt_prio_ < this->coex_rx_prio_ ? this->coex_hunt_prio_
                                                                                       : this->coex_rx_prio_);
  esp_ieee802154_coex_config_t coex = {};
  coex.idle = IEEE802154_IDLE;
  coex.txrx = s_coex_listen;      // RX scene = listening; raised per reply in reply_task
  coex.txrx_at = s_coex_tx;
  esp_ieee802154_set_coex_config(coex);
#endif
  KZL_CHECK(esp_ieee802154_set_channel(this->channel_));
  // The default (max ~20 dBm) browned out the C6 on weak USB power (BOD reset on every reply).
  KZL_CHECK(esp_ieee802154_set_txpower(this->tx_power_));
  KZL_CHECK(esp_ieee802154_set_panid(this->pan_id_));
  KZL_CHECK(esp_ieee802154_set_short_address(CTRL_SHORT));
  KZL_CHECK(esp_ieee802154_set_extended_address(ext_le));
  KZL_CHECK(esp_ieee802154_set_coordinator(false));
  KZL_CHECK(esp_ieee802154_set_promiscuous(false));
  KZL_CHECK(esp_ieee802154_set_rx_when_idle(true));
  KZL_CHECK(esp_ieee802154_receive());
#undef KZL_CHECK
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
  {
    esp_timer_create_args_t ta = {};
    ta.callback = stall_timer_cb;
    ta.dispatch_method = ESP_TIMER_TASK;
    ta.name = "kzl_stall";
    if (esp_timer_create(&ta, &s_stall_timer) == ESP_OK &&
        esp_timer_start_periodic(s_stall_timer, (uint64_t) bwry22_sched::STALL_STEP_US) == ESP_OK) {
      this->planner_.set_arm(true);
    } else {
      ESP_LOGW(TAG, "stall guard timer not started - window edges only from the loop");
    }
  }
#endif
  return true;
}

static const char *reset_reason_text(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:
      return "power-on";
    case ESP_RST_EXT:
      return "external reset";
    case ESP_RST_SW:
      return "software restart";
    case ESP_RST_PANIC:
      return "PANIC (exception / stack overflow / abort)";
    case ESP_RST_INT_WDT:
      return "INTERRUPT WATCHDOG";
    case ESP_RST_TASK_WDT:
      return "TASK WATCHDOG";
    case ESP_RST_WDT:
      return "WATCHDOG";
    case ESP_RST_DEEPSLEEP:
      return "deep sleep wake";
    case ESP_RST_BROWNOUT:
      return "BROWNOUT";
    case ESP_RST_SDIO:
      return "SDIO reset";
    default:
      return "reset (other)";
  }
}

/// Previous run: reset reason + breadcrumb (bwry22_crumb.h) -> log + optional "Last reset" text sensor.
void Bwry22Controller::crumb_report_() {
  const esp_reset_reason_t rr = esp_reset_reason();
  const bwry22_crumb::Crumb prev = bwry22_crumb::begin(s_crumb);
  char buf[192];
  bwry22_crumb::format(buf, sizeof(buf), reset_reason_text(rr), prev);
  this->last_reset_ = buf;
  this->last_reset_abnormal_ = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT ||
                               rr == ESP_RST_WDT || rr == ESP_RST_BROWNOUT;
  if (this->last_reset_abnormal_)
    ESP_LOGW(TAG, "last reset: %s", buf);
  else
    ESP_LOGI(TAG, "last reset: %s", buf);
  if (this->last_reset_sensor_ != nullptr)
    this->last_reset_sensor_->publish_state(this->last_reset_);
}

/// Once per second from the loop: uptime + (every 10 s) the smallest free loop-task stack into the breadcrumb.
void Bwry22Controller::crumb_tick_(uint32_t now_ms) {
  if (now_ms - this->crumb_ms_ < 1000)
    return;
  this->crumb_ms_ = now_ms;
  s_crumb.uptime_s = now_ms / 1000;
  if (++this->crumb_n_ % 10 == 1) {
    // FreeRTOS on ESP-IDF counts the stack in bytes
    const uint32_t free_b = (uint32_t) uxTaskGetStackHighWaterMark(nullptr);
    bwry22_crumb::note_stack(s_crumb, free_b);
  }
}

void Bwry22Controller::setup() {
  (void) s_core_log_installed;
  this->crumb_report_();
  this->radio_ok_ = this->radio_init_();
  if (!this->radio_ok_) {
    this->mark_failed();
    return;
  }
  this->last_stats_ms_ = millis();
  this->radio_listening_ = true;
#ifdef USE_BWRY22_BRIDGE
  this->sched_restore_();  // the bridge front (setup priority DATA) has assigned its table already
  return;
#endif
  this->load_slots();  // normally done by the first node's setup()
  this->sched_restore_();
  if (this->pairing_switch_ != nullptr)
    this->pairing_switch_->publish_state(false);
  if (this->add_node_text_ != nullptr)
    this->add_node_text_->publish_state("");
  this->publish_discovered_();
  char msg[96];
  snprintf(msg, sizeof(msg), "Ready - %d of %d slots in use", this->slots_.count_used(), this->n_nodes_);
  this->publish_status_(msg);
}

// Wi-Fi and 802.15.4 share one RF front-end on the C6. With the 802.15.4 receiver permanently on,
// the Wi-Fi scan never gets airtime ("No networks found"), so the station can never join. While
// Wi-Fi is not connected the receiver is put to sleep; once connected the coexistence arbiter
// time-slices both. Display nodes simply miss check-ins while the controller is offline.
bool Bwry22Controller::wifi_allows_radio_() {
#ifdef USE_WIFI
  if (!this->pause_without_wifi_ || wifi::global_wifi_component == nullptr)
    return true;
  return wifi::global_wifi_component->is_connected();
#else
  return true;
#endif
}

#ifdef USE_WIFI
// ---- one-shot reachability diagnostic: ping the default gateway with the 802.15.4 receiver
// off (phase 1) and on (phase 2). Tells a coexistence problem apart from a network problem.
static volatile uint32_t s_ping_ok = 0, s_ping_fail = 0, s_ping_rtt_sum = 0;
static volatile bool s_ping_done = false;
static void ping_ok_cb(esp_ping_handle_t h, void *) {
  uint32_t rtt = 0;
  esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &rtt, sizeof(rtt));
  s_ping_ok = s_ping_ok + 1;
  s_ping_rtt_sum = s_ping_rtt_sum + rtt;
}
static void ping_fail_cb(esp_ping_handle_t, void *) { s_ping_fail = s_ping_fail + 1; }
static void ping_end_cb(esp_ping_handle_t h, void *) {
  s_ping_done = true;
  esp_ping_delete_session(h);
}

bool Bwry22Controller::start_gw_ping_() {
  esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ip{};
  if (nif == nullptr || esp_netif_get_ip_info(nif, &ip) != ESP_OK || ip.gw.addr == 0)
    return false;
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  cfg.count = 8;
  cfg.interval_ms = 500;
  cfg.timeout_ms = 800;
  ip_addr_set_ip4_u32(&cfg.target_addr, ip.gw.addr);
  esp_ping_callbacks_t cbs = {};
  cbs.on_ping_success = ping_ok_cb;
  cbs.on_ping_timeout = ping_fail_cb;
  cbs.on_ping_end = ping_end_cb;
  esp_ping_handle_t h;
  s_ping_ok = s_ping_fail = s_ping_rtt_sum = 0;
  s_ping_done = false;
  if (esp_ping_new_session(&cfg, &cbs, &h) != ESP_OK)
    return false;
  esp_ping_start(h);
  return true;
}

void Bwry22Controller::log_gw_ping_(const char *phase) {
  const uint32_t ok = s_ping_ok, fail = s_ping_fail;
  ESP_LOGW(TAG, "DIAG ping gateway, 802.15.4 receiver %s: %" PRIu32 "/%" PRIu32 " replies, avg %" PRIu32 " ms", phase,
           ok, ok + fail, ok ? s_ping_rtt_sum / ok : 0);
}
#endif

void Bwry22Controller::set_receiver_(bool on) {
  if (on) {
    esp_ieee802154_set_rx_when_idle(true);
    esp_err_t err = esp_ieee802154_receive();
    ESP_LOGI(TAG, "802.15.4 receiver on (%s)", esp_err_to_name(err));
  } else {
    esp_ieee802154_set_rx_when_idle(false);
    esp_err_t err = esp_ieee802154_sleep();
    ESP_LOGI(TAG, "802.15.4 receiver paused (%s)", esp_err_to_name(err));
  }
  this->radio_listening_ = on;
}

void Bwry22Controller::update_radio_gate_() {
  const bool wifi_ok = this->wifi_allows_radio_();
#ifdef USE_WIFI
  // diagnostic state machine (runs once after the first Wi-Fi connection)
  if (this->diag_state_ == 0 && wifi_ok && this->pause_without_wifi_) {
    if (this->radio_listening_)
      this->set_receiver_(false);
    if (this->start_gw_ping_()) {
      ESP_LOGW(TAG, "DIAG: Wi-Fi connected, pinging gateway with the 802.15.4 receiver OFF");
      this->diag_state_ = 1;
    } else {
      this->diag_state_ = 9;
    }
    return;
  }
  if (this->diag_state_ == 1) {
    if (!s_ping_done)
      return;
    this->log_gw_ping_("OFF");
    this->set_receiver_(true);
    if (this->start_gw_ping_()) {
      this->diag_state_ = 2;
    } else {
      this->diag_state_ = 9;
    }
    return;
  }
  if (this->diag_state_ == 2) {
    if (!s_ping_done)
      return;
    this->log_gw_ping_("ON");
    this->diag_state_ = 9;
  }
#endif
  if (wifi_ok != this->radio_listening_) {
    ESP_LOGI(TAG, "Wi-Fi %s", wifi_ok ? "connected" : "not connected - pausing 802.15.4 receiver so Wi-Fi can scan");
    this->set_receiver_(wifi_ok);
  }
}


// ---- listening-priority scheduler ------------------------------------------------------------
// One RF front-end: a high listening priority starves Wi-Fi (HA disconnects), a low/idle one starves
// the nodes. bwry22_sched::Planner decides per loop tick (controller-bridge-mode group 9, owner decision
// 2026-12-23): HIGH for transfers and tap listen windows (never cut) and for admitted +-60 ms windows around
// predicted check-ins, all within 25 % of every sliding second; hunt windows at the hunt level (MIDDLE, Wi-Fi may
// preempt them); everything else at the configured base priority (coex_rx_priority). Close to a window edge the
// loop runs continuously (HighFrequencyLoopRequester) so the edges are switched within ~1-3 ms.
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
static void apply_listen_prio(ieee802154_coex_event_t ev) {
  if (s_coex_listen == ev)
    return;
  s_coex_listen = ev;
  if (s_tx_busy)
    return;  // reply_task applies s_coex_listen after the TX
  coex_set_txrx(ev);
  // Belt and braces: leave and re-enter RX so the driver applies the RX-scene priority itself
  // (costs well under 1 ms of listening; skipped while a frame is being transmitted).
  if (esp_ieee802154_get_state() == ESP_IEEE802154_RADIO_RECEIVE && !s_tx_busy) {
    esp_ieee802154_sleep();
    esp_ieee802154_receive();
  }
}
#endif

void Bwry22Controller::sched_on_event_(const RadioEvent &e, int64_t now) {
  if (e.node_idx < 0 || e.node_idx >= this->n_nodes_)
    return;
  bwry22_sched::Event se{e.type, e.flags, e.action, e.status == ST_OK, e.seq, e.interval_s, e.new_interval};
  this->planner_.on_event(this->sched_, e.node_idx, se, e.t_rx_us != 0 ? e.t_rx_us : now);
}

#ifdef USE_BWRY22_BRIDGE
void Bwry22Controller::bridge_sim_heard(const RadioEvent &e) { this->sched_on_event_(e, esp_timer_get_time()); }
#endif

void Bwry22Controller::sched_update_(int64_t now) {
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
  // tap listen windows (change nfc-tap-event, design decision 9): a tap is reported at a random time, the display
  // repeats its TAP CHECKIN every 80-95 ms for 1 s, so a 120 ms HIGH run at least every 800 ms catches one attempt
  bool tap = false;
  if (this->nfc_tap_listen_) {
    for (int i = 0; i < this->n_nodes_ && !tap; i++)
      tap = this->front_used_(i) && this->front_tap_wanted_(i);
  }
  if (tap != this->tap_high_) {
    this->tap_high_ = tap;
    ESP_LOGD(TAG, "tap listen windows %s", tap ? "on" : "off");
  }
  const bwry22_sched::Level lvl =
      this->planner_.update(now, this->sched_, this->n_nodes_, [this](int i) { return this->front_used_(i); }, tap,
                            this->pairing_);
  apply_listen_prio(lvl == bwry22_sched::LEVEL_HIGH ? IEEE802154_HIGH
                                                    : (lvl == bwry22_sched::LEVEL_HUNT ? s_coex_hunt : s_coex_base));
  s_coex_reply = (this->planner_.high() || this->planner_.reply_room()) ? s_coex_tx : s_coex_hunt;
  {
    // hand the plan of the next 15 s to the stall guard (it acts only if this loop goes silent for 50 ms)
    const bwry22_sched::Planner::ArmedWin *w;
    const int na = this->planner_.armed(&w);
    const int64_t lb = this->planner_.load(now), lt = this->planner_.total_load(now);
    s_stall_idle = lvl == bwry22_sched::LEVEL_HUNT ? s_coex_hunt : s_coex_base;
    portENTER_CRITICAL(&s_stall_lock);
    s_stall.arm(now, w, na, this->planner_.tap_wanted(), this->planner_.tap_last(), this->planner_.cap_budget(),
                this->planner_.cap_total(), lb, lt, s_stall_timer != nullptr);
    portEXIT_CRITICAL(&s_stall_lock);
  }
  if (this->planner_.fast())
    this->high_freq_.start();
  else
    this->high_freq_.stop();
  if (lvl != this->sched_level_) {
    this->sched_level_ = lvl;
    ESP_LOGV(TAG, "listen priority %s", lvl == bwry22_sched::LEVEL_HIGH ? "HIGH" : (lvl ? "hunt" : "base"));
  }
#endif
}

void Bwry22Controller::on_shutdown() {
  s_crumb.stage = bwry22_crumb::ST_SHUTDOWN;
  if (!this->radio_ok_)
    return;
  for (int i = 0; i < this->n_nodes_; i++)
    s_snap_euis[i] = this->front_used_(i) ? this->front_eui_(i) : nullptr;
  bwry22_sched::snap_save(&s_snap_hdr, s_snap, this->n_nodes_, this->sched_, s_snap_euis, esp_timer_get_time(),
                          esp_rtc_get_time_us());
  ESP_LOGI(TAG, "check-in predictions of %d entries kept for the restart", this->n_nodes_);
}

void Bwry22Controller::sched_restore_() {
  for (int i = 0; i < this->n_nodes_; i++)
    s_snap_euis[i] = this->front_used_(i) ? this->front_eui_(i) : nullptr;
  const int n = bwry22_sched::snap_restore(&s_snap_hdr, s_snap, BWRY22_RADIO_CAP, this->n_nodes_, this->sched_,
                                           s_snap_euis, esp_timer_get_time(), esp_rtc_get_time_us());
  if (n < 0)
    ESP_LOGI(TAG, "no check-in predictions from before the restart (power-on / too old) - hunting for the nodes");
  else
    ESP_LOGI(TAG, "check-in predictions restored for %d node(s) - their next check-in falls into a window", n);
}

void Bwry22Controller::loop() {
  if (!this->radio_ok_)
    return;
  s_crumb.stage = bwry22_crumb::ST_EVENTS;
  this->update_radio_gate_();
  RadioEvent e;
  const int64_t now_us = esp_timer_get_time();
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
  {
    // the loop is back: close a run the stall guard still has open and account its runs before planning
    bwry22_sched::Iv runs[bwry22_sched::StallGuard::RUNS_N];
    bool rb[bwry22_sched::StallGuard::RUNS_N];
    portENTER_CRITICAL(&s_stall_lock);
    const bool stalled = s_stall.stalled();
    s_stall.resume(now_us);
    const int nr = s_stall.take_runs(runs, rb, bwry22_sched::StallGuard::RUNS_N);
    portEXIT_CRITICAL(&s_stall_lock);
    if (nr > 0)
      this->planner_.note_runs(runs, rb, nr);
    if (stalled)
      this->stall_count_++;
  }
#endif
  for (int n = 0; n < 16 && xQueueReceive(s_evt_q, &e, 0) == pdTRUE; n++) {
    this->sched_on_event_(e, now_us);
    if (e.type == EVT_FW_BLOCK || (e.type == EVT_CHECKIN && e.action == ACT_FIRMWARE))
      this->fw_active_ms_ = millis();
    if (e.lat_us >= 0 && e.status == ST_OK) {
      s_lat_n++;
      s_lat_sum += e.lat_us;
      if (e.lat_us < s_lat_min)
        s_lat_min = e.lat_us;
      if (e.lat_us > s_lat_max)
        s_lat_max = e.lat_us;
    }
    if (e.node_idx >= 0 && e.node_idx < this->n_nodes_) {
      // the slot / entry may have been freed after the ISR looked the node up
      if (this->front_used_(e.node_idx) && memcmp(this->front_eui_(e.node_idx), e.eui, 8) == 0)
        this->front_event_(e);
      continue;
    }
    if (e.type == EVT_CHECKIN) {
#ifdef USE_BWRY22_BRIDGE
      if (this->bridge_ != nullptr)
        this->bridge_->on_unknown_checkin(e);
#else
      this->on_unknown_checkin_(e);
#endif
    }
  }
  this->fw_service_();
  s_crumb.stage = bwry22_crumb::ST_SCHED;
  if (this->radio_listening_) {
    this->sched_update_(esp_timer_get_time());
  } else {
    this->high_freq_.stop();
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
    portENTER_CRITICAL(&s_stall_lock);
    s_stall.arm(esp_timer_get_time(), nullptr, 0, false, 0, 0, 0, 0, 0, false);  // receiver paused: guard off
    portEXIT_CRITICAL(&s_stall_lock);
#endif
  }
  s_crumb.stage = bwry22_crumb::ST_OTHER;
  const uint32_t now = millis();
  this->crumb_tick_(now);
#ifndef USE_BWRY22_BRIDGE
  if (now - this->last_discovered_expire_ms_ >= DISCOVERED_REPUBLISH_MS) {
    this->last_discovered_expire_ms_ = now;
    if (this->discovered_.expire(now, DISCOVERED_MAX_AGE_MS))
      this->publish_discovered_();
  }
#endif
  if (now - this->last_stats_ms_ >= STATS_PERIOD_MS) {
    this->last_stats_ms_ = now;
    this->log_stats_();
  }
  s_crumb.stage = bwry22_crumb::ST_OUTSIDE;
}

void Bwry22Controller::log_stats_() {
  ESP_LOGI(TAG,
           "stats: rx=%" PRIu32 " other=%" PRIu32 " checkin=%" PRIu32 " block_req=%" PRIu32 " done=%" PRIu32
           " tx_ok=%" PRIu32 " tx_fail=%" PRIu32 " busy=%" PRIu32 " qdrop=%" PRIu32,
           s_rx_frames, s_rx_other, s_checkins, s_block_reqs, s_dones, s_tx_ok, s_tx_fail, s_busy_skip, s_q_drops);
  if (s_lat_n)
    ESP_LOGI(TAG, "reply latency us min/avg/max = %" PRId32 "/%" PRId32 "/%" PRId32, s_lat_min,
             (int32_t) (s_lat_sum / s_lat_n), s_lat_max);
  if (s_fw_block_reqs || s_fw_dones)
    ESP_LOGI(TAG, "firmware: fw_block_req=%" PRIu32 " window_miss=%" PRIu32 " fw_done=%" PRIu32, s_fw_block_reqs,
             s_fw_misses, s_fw_dones);
  if (s_nfc_dones)
    ESP_LOGI(TAG, "nfc: nfc_done=%" PRIu32, s_nfc_dones);
  const bwry22_sched::Planner::Stats st = this->planner_.take_stats();
  if (st.span_us > 0)
    ESP_LOGI(TAG,
             "listen: HIGH %.1f %% (max %.0f ms in 1 s), budget %.1f %% (max %.0f ms), windows %" PRIu32
             " granted / %" PRIu32 " cut (guard %" PRIu32 "), check-ins %" PRIu32 " in window / %" PRIu32
             " outside, offset %+.0f..%+.0f ms, late taps %" PRIu32 ", replies at hunt level %" PRIu32
             ", windows +-%.0f ms (shrunk %" PRIu32 "), loop stalls %" PRIu32 " (guard HIGH %.0f ms)",
             100.0 * (double) st.high_us / (double) st.span_us, st.max_load_us / 1000.0,
             100.0 * (double) st.budget_us / (double) st.span_us, st.max_budget_us / 1000.0, st.granted, st.cut, st.guard,
             st.in_window, st.outside, st.off_min_us / 1000.0, st.off_max_us / 1000.0, st.tap_trim, st.reply_low,
             st.half_us / 1000.0, st.shrunk, this->stall_count_, st.stall_us / 1000.0);
  this->stall_count_ = 0;
  // diagnostics (incident 2026-12-26): the previous reset and the loop-task stack reserve, repeated every 5 min so
  // they can be read later in the ESPHome Builder logs
  ESP_LOGI(TAG, "diag: loop stack min free %" PRIu32 " B; last reset: %s", s_crumb.loop_stack_min,
           this->last_reset_.c_str());
}

void Bwry22Controller::dump_config() {
  uint8_t ext[8] = {0};
  esp_read_mac(ext, ESP_MAC_IEEE802154);
  ESP_LOGCONFIG(TAG,
                "BWRY 2.2 HA controller:\n"
                "  Channel: %u\n"
                "  PAN ID: 0x%04X, short 0x0000\n"
                "  TX power: %d dBm\n"
                "  Controller EUI-64: %02x%02x%02x%02x%02x%02x%02x%02x\n"
                "  Coexistence: %s (rx prio %u, txrx prio %u)\n"
                "  Pause receiver without Wi-Fi: %s\n"
                "  Node firmware: %s\n"
                "  NFC tap listen windows: %s (%" PRIu32 " ms every %" PRIu32 " ms)\n"
                "  Slots: %d (%d in use), pairing timeout %" PRIu32 " s",
                this->channel_, this->pan_id_, this->tx_power_, ext[0], ext[1], ext[2], ext[3], ext[4], ext[5],
                ext[6], ext[7],
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
                "Wi-Fi + 802.15.4 software coexistence",
#else
                "OFF",
#endif
                this->coex_rx_prio_, this->coex_txrx_prio_, YESNO(this->pause_without_wifi_),
                s_fw.ok ? "embedded" : "none", YESNO(this->nfc_tap_listen_), bwry22_tap::LISTEN_WINDOW_MS,
                bwry22_tap::LISTEN_PERIOD_MS, this->n_nodes_, this->slots_.count_used(),
                this->pairing_timeout_ms_ / 1000);
  ESP_LOGCONFIG(TAG,
                "  Listen budget: HIGH <= %u %% of every second (windows +-%u..%u ms adaptive, tap window %" PRIu32
                " ms at least every %" PRIu32 " ms), hunt prio %u, stall guard %s",
                (unsigned) (bwry22_sched::BUDGET_US * 100 / bwry22_sched::BUDGET_SPAN_US),
                (unsigned) (bwry22_sched::PRED_HALF_US / 1000), (unsigned) (bwry22_sched::PRED_HALF_WIDE_US / 1000),
                bwry22_tap::LISTEN_WINDOW_MS, bwry22_tap::LISTEN_PERIOD_MS, this->coex_hunt_prio_,
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
                s_stall_timer != nullptr ? "on" : "OFF"
#else
                "n/a"
#endif
  );
  ESP_LOGCONFIG(TAG, "  Last reset: %s", this->last_reset_.c_str());
  if (s_fw.ok)
    ESP_LOGCONFIG(TAG, "  Node firmware release: fw %u, slot A %" PRIu32 " B (crc %08" PRIx32 "), slot B %" PRIu32
                       " B (crc %08" PRIx32 ")",
                  s_fw.version, s_fw.len[0], s_fw.crc[0], s_fw.len[1], s_fw.crc[1]);
  if (this->is_failed())
    ESP_LOGE(TAG, "  802.15.4 radio init FAILED");
}

// ================================================================ slot pool (controller)

#ifndef USE_BWRY22_BRIDGE
// slot front of the radio core
bool Bwry22Controller::front_used_(int idx) const { return this->slots_.used(idx); }
const uint8_t *Bwry22Controller::front_eui_(int idx) const { return this->slots_.eui(idx); }
void Bwry22Controller::front_event_(const RadioEvent &e) { this->nodes_[e.node_idx]->on_event(e); }
bool Bwry22Controller::front_tap_wanted_(int idx) const { return this->nodes_[idx]->tap_listen_wanted(); }
#else
// bridge front of the radio core (bwry22_bridge.h)
bool Bwry22Controller::front_used_(int idx) const { return this->bridge_ != nullptr && this->bridge_->used(idx); }
const uint8_t *Bwry22Controller::front_eui_(int idx) const { return this->bridge_->eui(idx); }
void Bwry22Controller::front_event_(const RadioEvent &e) { this->bridge_->on_radio_event(e); }
bool Bwry22Controller::front_tap_wanted_(int idx) const { return this->bridge_->tap_wanted(idx); }

void Bwry22Controller::attach_bridge(Bwry22Bridge *b, int n) {
  this->bridge_ = b;
  this->n_nodes_ = n < BWRY22_RADIO_CAP ? n : BWRY22_RADIO_CAP;
  portENTER_CRITICAL(&s_lock);
  memset(s_nodes, 0, sizeof(RadioNode) * this->n_nodes_);
  s_n_nodes = this->n_nodes_;
  portEXIT_CRITICAL(&s_lock);
}

void Bwry22Controller::bridge_assign(int idx, const uint8_t *eui, bool image_enabled) {
  if (idx < 0 || idx >= this->n_nodes_)
    return;
  portENTER_CRITICAL(&s_lock);
  RadioNode *t = &s_nodes[idx];
  memset(t, 0, sizeof(*t));
  memcpy(t->eui, eui, 8);
  t->image_enabled = image_enabled;
  t->used = true;
  portEXIT_CRITICAL(&s_lock);
  this->sched_[idx] = bwry22_sched::NodeSched{};
  this->sched_[idx].assigned_us = esp_timer_get_time();
  this->planner_.drop_node(idx);
}

void Bwry22Controller::bridge_release(int idx) {
  if (idx >= 0 && idx < this->n_nodes_)
    this->radio_release_(idx);
}
#endif

void Bwry22Controller::set_interval_hint(int idx, uint16_t seconds) {
  if (idx >= 0 && idx < this->n_nodes_)
    this->sched_[idx].hint_interval = seconds;
}

void Bwry22Controller::load_slots() {
  if (this->slots_loaded_)
    return;
  this->slots_loaded_ = true;
  this->slots_pref_ = global_preferences->make_preference<bwry22_slots::Table>(SLOT_PREF_KEY, true);
  static bwry22_slots::Table saved;  // static: keep 400 B off the loop task stack
  memset(&saved, 0, sizeof(saved));
  const bool ok = this->slots_pref_.load(&saved) && saved.magic == bwry22_slots::TABLE_MAGIC;
  const int dropped = this->slots_.init(this->n_nodes_, ok ? &saved : nullptr);
  if (dropped > 0)
    ESP_LOGW(TAG, "max_nodes reduced to %d: %d paired node(s) in higher slots forgotten", this->n_nodes_, dropped);
  uint8_t seeds[bwry22_slots::MAX_SLOTS][8] = {};
  for (int i = 0; i < this->n_nodes_; i++)
    memcpy(seeds[i], this->nodes_[i]->seed_eui_le(), 8);
  bwry22_slots::SeedAction act[bwry22_slots::MAX_SLOTS]{};
  const bool changed = this->slots_.apply_seeds(seeds, act);
  for (int i = 0; i < this->n_nodes_; i++) {
    if (act[i] == bwry22_slots::SEED_NONE)
      continue;
    char eui[17];
    bwry22_slots::format_eui(eui, seeds[i]);
    ESP_LOGI(TAG, "slot %d (%s): node %s from YAML nodes: (%s)", i + 1, this->nodes_[i]->get_name(), eui,
             act[i] == bwry22_slots::SEED_INITIAL   ? "initial seed"
             : act[i] == bwry22_slots::SEED_MOVED ? "YAML changed, moved from another slot"
                                                    : "YAML changed");
  }
  if (changed || dropped > 0)
    this->save_slots_(true);
  ESP_LOGI(TAG, "slot table %s: %d of %d slots in use", ok ? "loaded" : "created", this->slots_.count_used(),
           this->n_nodes_);
  for (int i = 0; i < this->n_nodes_; i++) {
    if (!this->slots_.used(i))
      continue;
    this->radio_assign_(i, this->slots_.eui(i));
    this->nodes_[i]->on_assigned(this->slots_.eui(i), false);
  }
}

void Bwry22Controller::save_slots_(bool sync) {
  if (!this->slots_pref_.save(&this->slots_.table()))
    ESP_LOGE(TAG, "slot table: saving to flash failed");
  if (sync)
    global_preferences->sync();
}

const bwry22_slots::SlotRecord *Bwry22Controller::slot_record(int idx) const {
  return this->slots_.used(idx) ? &this->slots_.rec(idx) : nullptr;
}

void Bwry22Controller::store_fw_state(int idx, uint16_t fw, uint8_t ota, uint16_t failed, uint8_t fail_kind) {
  if (this->slots_.set_fw(idx, fw, ota, failed, fail_kind))
    this->save_slots_(false);  // flushed with the regular preference writes
}

void Bwry22Controller::radio_assign_(int idx, const uint8_t *eui) {
  portENTER_CRITICAL(&s_lock);
  RadioNode *t = &s_nodes[idx];
  memset(t, 0, sizeof(*t));
  memcpy(t->eui, eui, 8);
  t->image_enabled = this->nodes_[idx]->image_transfer();
  t->used = true;
  portEXIT_CRITICAL(&s_lock);
  this->sched_[idx] = bwry22_sched::NodeSched{};
  this->sched_[idx].assigned_us = esp_timer_get_time();
  this->planner_.drop_node(idx);
}

void Bwry22Controller::radio_release_(int idx) {
  portENTER_CRITICAL(&s_lock);
  memset(&s_nodes[idx], 0, sizeof(RadioNode));  // also drops the image pointer: the ISR copies under this lock
  if (s_fw_busy_idx == idx)
    s_fw_busy_idx = -1;
  portEXIT_CRITICAL(&s_lock);
  this->sched_[idx] = bwry22_sched::NodeSched{};
  this->planner_.drop_node(idx);
}

uint8_t *Bwry22Controller::take_spare_buffer() {
  uint8_t *b = this->spare_buf_;
  this->spare_buf_ = nullptr;
  if (b == nullptr) {
    RAMAllocator<uint8_t> alloc(RAMAllocator<uint8_t>::ALLOC_INTERNAL);
    b = alloc.allocate(bwry22_image::FRAME_BYTES);
  }
  return b;
}

void Bwry22Controller::give_spare_buffer(uint8_t *buf) {
  if (buf == nullptr)
    return;
  if (this->spare_buf_ == nullptr) {
    this->spare_buf_ = buf;
    return;
  }
  RAMAllocator<uint8_t> alloc(RAMAllocator<uint8_t>::ALLOC_INTERNAL);
  alloc.deallocate(buf, bwry22_image::FRAME_BYTES);
}

void Bwry22Controller::publish_status_(const std::string &msg) {
  ESP_LOGI(TAG, "%s", msg.c_str());
  if (this->status_sensor_ != nullptr)
    this->status_sensor_->publish_state(msg.substr(0, HA_STATE_MAX));
}

void Bwry22Controller::publish_discovered_() {
  if (this->discovered_sensor_ != nullptr)
    this->discovered_sensor_->publish_state(this->discovered_.format(HA_STATE_MAX));
  this->last_discovered_expire_ms_ = millis();
}

bool Bwry22Controller::adopt_(const uint8_t *eui, int slot, const char *how) {
  char es[17];
  bwry22_slots::format_eui(es, eui);
  char msg[200];
  int idx = -1;
  const auto r = this->slots_.assign(eui, slot, &idx);
  if (r != bwry22_slots::ASSIGN_OK) {
    if (r == bwry22_slots::ASSIGN_ALREADY || r == bwry22_slots::ASSIGN_SLOT_BUSY) {
      snprintf(msg, sizeof(msg), "Not paired %s: %s (slot %d, %s)", es, bwry22_slots::assign_result_str(r), idx + 1,
               this->nodes_[idx]->get_name());
    } else {
      snprintf(msg, sizeof(msg), "Not paired %s: %s (max_nodes %d)", es, bwry22_slots::assign_result_str(r),
               this->n_nodes_);
    }
    ESP_LOGW(TAG, "%s", msg);
    this->publish_status_(msg);
    return false;
  }
  this->save_slots_(true);
  this->radio_assign_(idx, eui);
  if (this->discovered_.remove(eui))
    this->publish_discovered_();
  this->nodes_[idx]->on_assigned(eui, true);
  snprintf(msg, sizeof(msg), "Paired %s into slot %d (%s) - %s", es, idx + 1, this->nodes_[idx]->get_name(), how);
  this->publish_status_(msg);
  return true;
}

bool Bwry22Controller::adopt_eui(const std::string &text) {
  uint8_t eui[8];
  int slot = 0;
  if (!bwry22_slots::parse_eui_slot(text, eui, &slot) || bwry22_slots::eui_is_zero(eui)) {
    this->publish_status_("Add node: '" + text.substr(0, 40) + "' is not a 16-digit EUI-64 (e.g. 0123456789abcdef)");
    return false;
  }
  if (slot < 0 || slot > this->n_nodes_) {
    this->publish_status_("Add node: slot must be 1.." + std::to_string(this->n_nodes_));
    return false;
  }
  return this->adopt_(eui, slot > 0 ? slot - 1 : -1, "added by EUI");
}

bool Bwry22Controller::remove_slot(int slot) {
  const int idx = slot - 1;
  if (idx < 0 || idx >= this->n_nodes_) {
    this->publish_status_("Remove: no slot " + std::to_string(slot));
    return false;
  }
  if (!this->slots_.used(idx)) {
    this->publish_status_("Remove: slot " + std::to_string(slot) + " (" + this->nodes_[idx]->get_name() +
                          ") is already free");
    return false;
  }
  char es[17];
  bwry22_slots::format_eui(es, this->slots_.eui(idx));
  this->slots_.release(idx);
  this->save_slots_(true);
  this->radio_release_(idx);
  this->nodes_[idx]->on_released();
  char msg[200];
  snprintf(msg, sizeof(msg), "Removed %s from slot %d (%s) - ignored until paired again", es, slot,
           this->nodes_[idx]->get_name());
  this->publish_status_(msg);
  return true;
}

void Bwry22Controller::release_node(int idx) { this->remove_slot(idx + 1); }

void Bwry22Controller::set_pairing(bool on) {
  if (on == this->pairing_) {
    if (this->pairing_switch_ != nullptr)
      this->pairing_switch_->publish_state(on);
    return;
  }
  this->pairing_ = on;
  if (this->pairing_switch_ != nullptr)
    this->pairing_switch_->publish_state(on);
  if (on) {
    this->set_timeout("pairing", this->pairing_timeout_ms_, [this]() { this->set_pairing(false); });
    const int free_slots = this->n_nodes_ - this->slots_.count_used();
    char msg[160];
    snprintf(msg, sizeof(msg), "Pairing mode on for %" PRIu32 " s - %d free slot(s); new nodes are adopted at their next check-in",
             this->pairing_timeout_ms_ / 1000, free_slots);
    this->publish_status_(msg);
  } else {
    this->cancel_timeout("pairing");
    this->publish_status_("Pairing mode off");
  }
}

void Bwry22Controller::on_unknown_checkin_(RadioEvent &e) {
  if (this->slots_.find(e.eui) >= 0)
    return;  // adopted after the ISR looked it up
  if (this->pairing_ && this->slots_.first_free() >= 0 && this->adopt_(e.eui, -1, "pairing mode")) {
    const int idx = this->slots_.find(e.eui);
    if (idx >= 0) {
      e.node_idx = (int16_t) idx;  // this check-in got a plain reply; take its readings and timing
      this->sched_on_event_(e, esp_timer_get_time());
      this->nodes_[idx]->on_event(e);
    }
    return;
  }
  const bool fresh = this->discovered_.add(e.eui, e.fw, e.rssi, e.ota, millis());
  if (fresh) {
    char eui[17];
    bwry22_slots::format_eui(eui, e.eui);
    ESP_LOGW(TAG, "Check-in from unknown node %s (rssi %d dBm, fw %04x) - %s", eui, e.rssi, e.fw,
             this->pairing_ ? "pairing mode on but no free slot (max_nodes)"
                            : "ignored; turn on 'Pairing mode' or enter its EUI in 'Add node EUI'");
  }
  if (fresh || millis() - this->last_discovered_expire_ms_ >= DISCOVERED_REPUBLISH_MS)
    this->publish_discovered_();
}

void PairingSwitch::write_state(bool state) { this->controller_->set_pairing(state); }

void AddNodeText::control(const std::string &value) {
  std::string v = value;
  while (!v.empty() && (v.back() == ' ' || v.back() == '\n'))
    v.pop_back();
  if (!v.empty())
    this->controller_->adopt_eui(v);
  this->publish_state("");
}

// ================================================================ node (one slot)
void Bwry22Node::set_seed_eui(uint64_t eui) {
  for (int i = 0; i < 8; i++)
    this->seed_eui_le_[i] = (uint8_t) (eui >> (8 * i));
}

void Bwry22Node::setup() {
  this->controller_->load_slots();  // first node: reads the slot table, assigns every slot (on_assigned)
  for (auto *n : this->numbers_)
    if (n != nullptr)
      n->restore();
  for (auto *t : this->lines_)
    if (t != nullptr)
      t->restore();
  if (this->accent_ != nullptr)
    this->accent_->restore();
  this->nfc_setup_();
  this->tap_setup_();
  if (this->assigned_) {
    this->activate_(false);
  } else {
    this->publish_empty_();
  }
}

void Bwry22Node::on_assigned(const uint8_t *eui_le, bool fresh) {
  memcpy(this->eui_le_, eui_le, 8);
  bwry22_slots::format_eui(this->eui_str_, this->eui_le_);
  this->assigned_ = true;
  if (fresh) {  // paired at run time (at boot setup() activates the slot after restoring its entities)
    this->reset_runtime_();
    this->activate_(true);
  }
}

void Bwry22Node::activate_(bool fresh) {
  if (this->eui_sensor_ != nullptr)
    this->eui_sensor_->publish_state(this->eui_str_);
  if (!fresh) {
    // last firmware state from NVS: the update entity is meaningful (and Install works) before the first
    // check-in after a controller restart
    const auto *r = this->controller_->slot_record(this->idx_);
    if (r != nullptr)
      this->core_.fw.restore(r->fw, r->ota, r->fw_failed, r->fail_kind);
  }
  if (this->numbers_[NUM_INTERVAL] != nullptr && this->numbers_[NUM_INTERVAL]->has_state())
    this->controller_->set_interval(this->idx_, (uint16_t) lroundf(this->numbers_[NUM_INTERVAL]->state));
  this->controller_->set_image_enabled(this->idx_, this->image_transfer_);
  if (this->up_to_date_ != nullptr)
    this->up_to_date_->publish_state(false);
  this->publish_rollback_();
  this->publish_update_();
  this->nfc_activate_();
  this->tap_push_config_();
  // first render once everything has been restored (other components' setup included)
  this->schedule_render_(fresh ? 500 : 3000);
}

void Bwry22Node::reset_runtime_() {
  this->core_.reset();  // check-ins, firmware state, NFC write history, taps (keeps auto_update / min interval)
  this->fw_warned_ = false;
  this->last_vbat_v_ = NAN;
  this->last_temp_c_ = NAN;
  this->committed_crc_ = 0;
  this->staged_ = false;
  this->render_pending_ = false;
  this->force_next_ = false;
  this->have_commit_ = false;
  this->led_on_[0] = this->led_on_[1] = false;
  this->led_req_mask_[0] = this->led_req_mask_[1] = 0;
  this->nfc_published_crc_ = 0;  // the radio entry was cleared (radio_assign_ / radio_release_)
  this->nfc_status_last_.clear();
  this->taps_ = 0;
}

void Bwry22Node::on_released() {
  this->assigned_ = false;
  memset(this->eui_le_, 0, sizeof(this->eui_le_));
  this->eui_str_[0] = 0;
  this->cancel_timeout("render");
  // the radio table entry (and its image pointer) was cleared under the lock before this call
  this->controller_->give_spare_buffer(this->img_buf_);
  this->img_buf_ = nullptr;
  this->reset_runtime_();
  for (auto *t : this->lines_)
    if (t != nullptr)
      t->clear();
  for (auto *o : this->leds_) {
    if (o != nullptr && o->get_state() != nullptr && o->get_state()->remote_values.is_on())
      o->get_state()->turn_off().perform();
  }
  this->nfc_rebuild_();  // free slot: nothing wanted
  this->publish_empty_();
}

/// Free slot: sensors unknown, texts empty, update entity "free slot".
void Bwry22Node::publish_empty_() {
  for (auto *s : {this->battery_voltage_, this->battery_level_, this->temperature_, this->rssi_, this->last_seen_,
                  this->checkin_count_}) {
    if (s != nullptr)
      s->publish_state(NAN);
  }
  if (this->up_to_date_ != nullptr)
    this->up_to_date_->invalidate_state();
  if (this->rollback_ != nullptr)
    this->rollback_->invalidate_state();
  if (this->eui_sensor_ != nullptr)
    this->eui_sensor_->publish_state("free");
  if (this->nfc_status_ != nullptr)
    this->nfc_status_->publish_state("free slot");
  if (this->nfc_writes_sensor_ != nullptr)
    this->nfc_writes_sensor_->publish_state(NAN);
  this->publish_update_();
}

void Bwry22Node::loop() {
  if (!this->assigned_)
    return;
  this->nfc_service_(false);
  const uint32_t now = millis();
  // a frame held back by the min refresh interval: render it again once the interval has passed
  if (this->staged_ && !this->render_pending_ && (now - this->last_commit_ms_) >= this->min_refresh_ms_) {
    this->render_pending_ = true;
    this->schedule_render_(0);
  }
  if (this->last_seen_ != nullptr && !this->last_seen_timestamp_ && this->core_.seen) {
    if (now - this->last_seen_publish_ms_ >= 10000) {
      this->last_seen_publish_ms_ = now;
      this->last_seen_->publish_state((now - this->core_.last_seen_ms) / 1000);
    }
  }
}

void Bwry22Node::dump_config() {
  char seed[17];
  bwry22_slots::format_eui(seed, this->seed_eui_le_);
  ESP_LOGCONFIG(TAG,
                "BWRY 2.2 HA slot %u '%s':\n"
                "  Node EUI-64: %s\n"
                "  YAML seed: %s\n"
                "  Image transfer: %s\n"
                "  Display: %s\n"
                "  NFC record: %s\n"
                "  NFC tap: %s (feedback %s, event entity %s)\n"
                "  Firmware update entity: %s (auto_update %s)",
                this->slot_, this->name_, this->assigned_ ? this->eui_str_ : "(free slot)",
                bwry22_slots::eui_is_zero(this->seed_eui_le_) ? "-" : seed, YESNO(this->image_transfer_),
                this->display_ != nullptr                       ? "own"
                : this->controller_->shared_display() != nullptr ? "shared"
                                                                 : "none",
                this->nfc_enabled_ ? (this->nfc_buf_ != nullptr ? "yes" : "NO BUFFER") : "disabled (nfc: false)",
                ONOFF(this->tap_on_), ONOFF(this->tap_feedback_), YESNO(this->tap_event_ != nullptr),
                YESNO(this->update_ != nullptr), YESNO(this->core_.fw.auto_update));
}

uint16_t Bwry22Node::interval_value() const {
  auto *n = this->numbers_[NUM_INTERVAL];
  return n != nullptr && n->has_state() ? (uint16_t) lroundf(n->state) : 0;
}

uint8_t Bwry22Node::nfc_mode_index() const {
  return this->nfc_mode_ != nullptr ? this->nfc_mode_->index() : (uint8_t) bwry22_nfc::MODE_HA_TAG;
}

std::string Bwry22Node::nfc_text(uint8_t kind) const {
  return kind < 2 && this->nfc_texts_[kind] != nullptr ? this->nfc_texts_[kind]->state : std::string();
}

std::string Bwry22Node::line(int i) const {
  if (i < 0 || i >= 3 || this->lines_[i] == nullptr)
    return "";
  return this->lines_[i]->state;
}

Color Bwry22Node::accent_color() const {
  switch (this->accent_ != nullptr ? this->accent_->index() : 0) {
    case 1:
      return Color(255, 200, 0);
    case 2:
      return Color(0, 0, 0);
    default:
      return Color(200, 0, 0);
  }
}

const char *Bwry22Node::accent_name() const {
  static const char *const NAMES[] = {"red", "yellow", "black"};
  uint8_t i = this->accent_ != nullptr ? this->accent_->index() : 0;
  return NAMES[i < 3 ? i : 0];
}

void Bwry22Node::on_event(const RadioEvent &e) {
  if (!this->assigned_)
    return;
  if (e.type == EVT_CHECKIN) {
    const uint32_t now = millis();
    const bool first = this->core_.on_checkin(now, e.crc);
    char temp[12];
    if (e.temp_cc == 0x7FFF)
      snprintf(temp, sizeof(temp), "n/a");
    else
      snprintf(temp, sizeof(temp), "%.2f", e.temp_cc / 100.0f);
    const char *st = e.status == ST_OK ? "ok" : e.status == ST_BUSY ? "SKIP(busy)" : "FAIL";
    ESP_LOGD(TAG,
             "%s: checkin seq=%u vbat=%umV temp=%s crc=%08" PRIx32 " fw=%04x ota=%02x bl=%u flags=%02x int=%us dlrssi=%d"
             " rssi=%d | rsp=%s%s%s act=%u led=%x/%u newint=%u lat=%" PRId32 "us",
             this->name_, e.seq, e.vbat_mv, temp, this->core_.displayed_crc, e.fw, e.ota, e.bl_ver, e.flags, e.interval_s,
             e.dl_rssi,
             e.rssi, st, e.status == ST_TX_FAIL ? "/" : "", e.status == ST_TX_FAIL ? tx_err_str(e.tx_err) : "",
             e.action, e.led_mask, e.led_ms, e.new_interval, e.lat_us);
    if (this->image_transfer_ && this->have_commit_ && e.fw < FW_IMAGE_MIN && !this->fw_warned_) {
      this->fw_warned_ = true;
      ESP_LOGW(TAG, "%s: node firmware %04x has no image support - image not offered (LED/interval still work)",
               this->name_, e.fw);
    }
    if (e.action == ACT_IMAGE && e.status == ST_OK)
      ESP_LOGI(TAG, "%s: image %08" PRIx32 " offered (%u bytes)", this->name_, e.offer_crc, e.img_len);

    if (e.vbat_mv != 0) {
      this->last_vbat_v_ = e.vbat_mv / 1000.0f;
      if (this->battery_voltage_ != nullptr)
        this->battery_voltage_->publish_state(this->last_vbat_v_);
      if (this->battery_level_ != nullptr) {
        // Rough CR2450 estimate: 3.0 V = 100 %, 2.4 V = 0 %, linear in between.
        float pct = (this->last_vbat_v_ - 2.4f) / 0.6f * 100.0f;
        this->battery_level_->publish_state(clamp(pct, 0.0f, 100.0f));
      }
    }
    if (e.temp_cc != 0x7FFF) {
      this->last_temp_c_ = e.temp_cc / 100.0f;
      if (this->temperature_ != nullptr)
        this->temperature_->publish_state(this->last_temp_c_);
    }
    if (this->rssi_ != nullptr)
      this->rssi_->publish_state(e.rssi);
    if (this->checkin_count_ != nullptr)
      this->checkin_count_->publish_state(this->core_.checkins);
    if (this->last_seen_ != nullptr) {
      if (this->last_seen_timestamp_) {
#ifdef USE_TIME
        auto *clock = this->controller_->get_time();
        if (clock != nullptr) {
          auto t = clock->utcnow();
          if (t.is_valid())
            this->last_seen_->publish_state((float) t.timestamp);
        }
#endif
      } else {
        this->last_seen_publish_ms_ = now;
        this->last_seen_->publish_state(0);
      }
    }
    if (e.led_cleared) {
      ESP_LOGI(TAG, "%s: LED action %x/%ums delivered", this->name_, e.led_mask, e.led_ms);
      this->led_on_[0] = this->led_on_[1] = false;
      this->led_req_mask_[0] = this->led_req_mask_[1] = 0;
      for (auto *o : this->leds_) {
        if (o != nullptr && o->get_state() != nullptr && o->get_state()->remote_values.is_on())
          o->get_state()->turn_off().perform();
      }
    }
    if (e.new_interval != 0 && e.status == ST_OK)
      ESP_LOGI(TAG, "%s: interval change %us -> %us sent", this->name_, e.interval_s, e.new_interval);
    if (e.action == ACT_FIRMWARE && e.status == ST_OK)
      ESP_LOGI(TAG, "%s: firmware %u offered for slot %c (%" PRIu32 " bytes, crc %08" PRIx32 ")", this->name_,
               e.fw_offer, e.fw_slot ? 'B' : 'A', e.fw_len, e.offer_crc);
    this->publish_up_to_date_();
    this->core_.fw.on_checkin(*this, this->name_, e.fw, e.ota, e.bl_ver, first, this->controller_->has_node_firmware(),
                              this->controller_->node_firmware_version(), now);
    this->publish_rollback_();
    this->publish_update_();
    this->tap_on_event_(e);
    this->nfc_on_event_(e);
  } else if (e.type == EVT_NFC_DONE) {
    this->nfc_on_event_(e);
  } else if (e.type == EVT_BLOCK && e.is_nfc) {
    if (e.status != ST_OK)
      ESP_LOGW(TAG, "%s: NFC record BLOCK @%u reply failed (%s)", this->name_, e.offset, tx_err_str(e.tx_err));
    else if (e.n == 0)
      ESP_LOGW(TAG, "%s: NFC record %08" PRIx32 " @%u not offered any more - node told to abort", this->name_, e.crc,
               e.offset);
    else if (e.offset == 0)
      ESP_LOGI(TAG, "%s: NFC record %08" PRIx32 " transfer started", this->name_, e.crc);
  } else if (e.type == EVT_BLOCK) {
    if (e.status != ST_OK) {
      ESP_LOGW(TAG, "%s: BLOCK @%u reply failed (%s)", this->name_, e.offset, tx_err_str(e.tx_err));
    } else if (e.n == 0) {
      ESP_LOGW(TAG, "%s: BLOCK_REQ for image %08" PRIx32 " @%u - not available any more, node told to abort",
               this->name_, e.crc, e.offset);
    } else if (e.offset == 0) {
      ESP_LOGI(TAG, "%s: image %08" PRIx32 " transfer started (%u bytes, %u per block)", this->name_, e.crc,
               e.img_len, e.n);
    } else {
      ESP_LOGI(TAG, "%s: image %08" PRIx32 " last block served (@%u)", this->name_, e.crc, e.offset);
    }
  } else if (e.type == EVT_FW_BLOCK) {
    if (e.status != ST_OK) {
      ESP_LOGW(TAG, "%s: FW_BLOCK @%" PRIu32 " reply failed (%s)", this->name_, e.fw_offset, tx_err_str(e.tx_err));
    } else if (e.n == 0) {
      ESP_LOGW(TAG, "%s: FW_BLOCK_REQ %08" PRIx32 " @%" PRIu32 " - firmware not offered any more, node told to abort",
               this->name_, e.crc, e.fw_offset);
    } else {
      if (e.fw_offset == 0)
        ESP_LOGI(TAG, "%s: firmware download started (slot %c, %" PRIu32 " bytes)", this->name_,
                 e.fw_slot ? 'B' : 'A', e.fw_len);
      this->core_.fw.on_block(e.fw_offset, e.n, e.fw_len);
      if (millis() - this->fw_progress_ms_ > 2000 || e.fw_offset + e.n >= e.fw_len) {
        this->fw_progress_ms_ = millis();
        ESP_LOGD(TAG, "%s: firmware %.0f %%", this->name_, this->core_.fw.progress);
        this->publish_update_();
      }
    }
  } else if (e.type == EVT_FW_DONE) {
    this->core_.fw.on_done(*this, this->name_, e.result, e.fw_slot, this->controller_->node_firmware_version(),
                           millis());
    this->publish_update_();
  } else if (e.type == EVT_DONE) {
    static const char *const RES[] = {"drawn OK", "CRC mismatch", "panel error", "transfer timeout"};
    const char *r = e.result < 4 ? RES[e.result] : "unknown";
    if (e.result == 0) {
      ESP_LOGI(TAG, "%s: DONE image %08" PRIx32 ": %s", this->name_, e.crc, r);
      this->core_.displayed_crc = e.crc;
      this->publish_up_to_date_();
    } else {
      ESP_LOGW(TAG, "%s: DONE image %08" PRIx32 ": %s (re-offered on next check-in)", this->name_, e.crc, r);
    }
  }
}

void Bwry22Node::on_number(uint8_t kind, float value) {
  switch (kind) {
    case NUM_INTERVAL:
      if (this->assigned_)
        this->controller_->set_interval(this->idx_, (uint16_t) lroundf(value));
      break;
    case NUM_LED_DURATION:
      this->led_ms_ = (uint16_t) lroundf(value);
      break;
    case NUM_MIN_REFRESH:
      this->min_refresh_ms_ = (uint32_t) lroundf(value) * 1000u;
      break;
    case NUM_NFC_MIN_INTERVAL:
      this->core_.nfc.set_min_interval_s((uint32_t) lroundf(value));
      this->nfc_service_(true);
      break;
    default:
      break;
  }
}

void Bwry22Node::schedule_render_(uint32_t delay_ms) {
  if (!this->assigned_)
    return;
  this->set_timeout("render", delay_ms, [this]() { this->render_now_(); });
}

void Bwry22Node::render_now_() {
  this->render_pending_ = false;
  if (!this->assigned_)
    return;
#ifdef USE_BWRY22_CONTENT
  if (this->content_ != nullptr && this->content_->render(this))
    return;  // image source: the pipeline handed over its frame (or keeps the last image)
#endif
  NodeRenderer *d = this->display_ != nullptr ? this->display_ : this->controller_->shared_display();
  if (d != nullptr)
    d->render_for(this);  // calls submit_image() synchronously
}

void Bwry22Node::on_content_changed() { this->schedule_render_(300); }

void Bwry22Node::on_button(uint8_t kind) {
  switch (kind) {
    case BTN_REMOVE:
      this->controller_->release_node(this->idx_);
      return;
    case BTN_IDENTIFY:
      if (!this->assigned_) {
        ESP_LOGW(TAG, "%s: identify - free slot", this->name_);
        return;
      }
      this->controller_->queue_led(this->idx_, IDENTIFY_LED_MASK, IDENTIFY_LED_MS);
      ESP_LOGI(TAG, "%s: identify - LED blink (%u ms) queued for the next check-in of %s", this->name_,
               IDENTIFY_LED_MS, this->eui_str_);
      return;
    default:
      break;
  }
  if (!this->assigned_) {
    ESP_LOGW(TAG, "%s: refresh - free slot", this->name_);
    return;
  }
  if (this->display_ == nullptr && this->controller_->shared_display() == nullptr) {
    ESP_LOGW(TAG, "%s: no display configured", this->name_);
    return;
  }
  this->force_next_ = true;
  this->schedule_render_(0);
}

void Bwry22Node::submit_image(const uint8_t *frame, uint32_t crc) {
  this->render_pending_ = false;
  if (!this->assigned_ || frame == nullptr)
    return;
  const bool force = this->force_next_;
  this->force_next_ = false;
  if (this->have_commit_ && crc == this->committed_crc_) {
    this->staged_ = false;  // content went back to what is already pending
    if (force) {
      ESP_LOGI(TAG, "%s: refresh pressed, image %08" PRIx32 " unchanged - offering it again", this->name_, crc);
      this->controller_->force_offer(this->idx_);
    } else {
      ESP_LOGV(TAG, "%s: render unchanged (%08" PRIx32 ")", this->name_, crc);
    }
    return;
  }
  const uint32_t now = millis();
  if (!force && this->have_commit_ && (now - this->last_commit_ms_) < this->min_refresh_ms_) {
    if (!this->staged_ || this->staged_crc_ != crc)
      ESP_LOGI(TAG, "%s: new image %08" PRIx32 " queued, min refresh interval - rendered again in %" PRIu32 " s",
               this->name_, crc, (this->min_refresh_ms_ - (now - this->last_commit_ms_)) / 1000);
    this->staged_ = true;
    this->staged_crc_ = crc;
    return;
  }
  this->staged_ = false;
  if (!this->commit_(frame))
    this->schedule_render_(COMMIT_RETRY_MS);
}

bool Bwry22Node::commit_(const uint8_t *frame) {
  uint8_t *buf = this->controller_->take_spare_buffer();
  if (buf == nullptr) {
    ESP_LOGE(TAG, "%s: no memory for the image buffer (%d B, free internal heap %u B) - retry in %" PRIu32 " s",
             this->name_, bwry22_image::FRAME_BYTES, (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             COMMIT_RETRY_MS / 1000);
    return false;
  }
  memcpy(buf, frame, bwry22_image::FRAME_BYTES);
  const uint32_t crc = bwry22_image::crc32_ieee(buf, bwry22_image::FRAME_BYTES);
  // pointer swap under the radio lock; after it the ISR can no longer reach the previous buffer
  this->controller_->publish_image(this->idx_, buf, crc, bwry22_image::FRAME_BYTES);
  this->controller_->give_spare_buffer(this->img_buf_);
  this->img_buf_ = buf;
  this->committed_crc_ = crc;
  this->have_commit_ = true;
  this->last_commit_ms_ = millis();
  ESP_LOGI(TAG, "%s: image %08" PRIx32 " pending (%s)", this->name_, crc,
           this->image_transfer_ ? "offered on next check-in" : "image transfer disabled for this node");
  this->publish_up_to_date_();
  return true;
}

void Bwry22Node::publish_up_to_date_() {
  if (this->up_to_date_ == nullptr || !this->assigned_)
    return;
  this->up_to_date_->publish_state(this->have_commit_ && this->core_.seen && this->core_.displayed_crc == this->committed_crc_);
}

void Bwry22Node::on_led_write(uint8_t kind, light::LightState *state) {
  if (!this->assigned_)
    return;
  const bool on = state->current_values.is_on();
  uint8_t mask = 0x8;  // W
  if (kind == LED_RGB) {
    const auto &v = state->current_values;
    mask = (v.get_red() > 0.5f ? 0x1 : 0) | (v.get_green() > 0.5f ? 0x2 : 0) | (v.get_blue() > 0.5f ? 0x4 : 0);
    if (mask == 0 && on)
      ESP_LOGW(TAG, "%s: LED RGB colour has no channel > 50%%, nothing to send", this->name_);
  }
  if (on) {
    if (!this->led_on_[kind] || mask != this->led_req_mask_[kind]) {
      this->led_on_[kind] = true;
      this->led_req_mask_[kind] = mask;
      this->push_led_();
    }
  } else if (this->led_on_[kind]) {
    this->led_on_[kind] = false;
    this->led_req_mask_[kind] = 0;
    this->push_led_();
  }
}

void Bwry22Node::push_led_() {
  const uint8_t mask = this->led_req_mask_[0] | this->led_req_mask_[1];
  this->controller_->queue_led(this->idx_, mask, this->led_ms_);
  if (mask)
    ESP_LOGI(TAG, "%s: LED %x/%ums queued for next check-in", this->name_, mask, this->led_ms_);
  else
    ESP_LOGI(TAG, "%s: pending LED action cancelled", this->name_);
}

// ---- NFC record (v1.2, change nfc-dynamic-ndef) ---------------------------------------------------
void Bwry22Node::nfc_setup_() {
  if (!this->nfc_enabled_)
    return;
  if (this->nfc_mode_ != nullptr)
    this->nfc_mode_->restore();
  for (auto *t : this->nfc_texts_)
    if (t != nullptr)
      t->restore();
  if (this->nfc_buf_ == nullptr) {
    RAMAllocator<uint8_t> alloc(RAMAllocator<uint8_t>::ALLOC_INTERNAL);  // read by the radio ISR
    this->nfc_buf_ = alloc.allocate(bwry22_nfc::IMG_LEN);
    if (this->nfc_buf_ == nullptr)
      ESP_LOGE(TAG, "%s: no internal RAM for the NFC record buffer (%u B)", this->name_, (unsigned) bwry22_nfc::IMG_LEN);
  }
  // write counter per slot (own preference key, the slot table layout stays unchanged)
  this->nfc_pref_ = global_preferences->make_preference<bwry22_nfc::Persist>(
      fnv1_hash(std::string("bwry22_nfc_") + std::to_string(this->slot_)));
  if (!this->nfc_pref_.load(&this->nfc_persist_))
    memset(&this->nfc_persist_, 0, sizeof(this->nfc_persist_));
}

void Bwry22Node::nfc_activate_() {
  if (!this->nfc_enabled_)
    return;
  const uint32_t writes = bwry22_nfc::persist_writes(this->nfc_persist_, this->eui_le_);
  if (writes == 0 && memcmp(this->nfc_persist_.eui, this->eui_le_, 8) != 0) {  // another node took the slot
    memset(&this->nfc_persist_, 0, sizeof(this->nfc_persist_));
    this->nfc_persist_.magic = bwry22_nfc::PERSIST_MAGIC;
    memcpy(this->nfc_persist_.eui, this->eui_le_, 8);
    this->nfc_store_();
  }
  if (this->nfc_writes_sensor_ != nullptr)
    this->nfc_writes_sensor_->publish_state(this->nfc_persist_.writes);
  this->nfc_rebuild_();
  this->nfc_service_(true);
}

void Bwry22Node::nfc_store_() { this->nfc_pref_.save(&this->nfc_persist_); }

void Bwry22Node::on_nfc_changed() {
  this->nfc_rebuild_();
  this->nfc_service_(true);
}

/// Build the wanted image from the NFC entities; a changed crc restarts the 30 s stability time.
void Bwry22Node::nfc_rebuild_() {
  if (!this->nfc_enabled_)
    return;
  const uint8_t mode = this->nfc_mode_ != nullptr ? this->nfc_mode_->index() : (uint8_t) bwry22_nfc::MODE_HA_TAG;
  const std::string url = this->nfc_texts_[NFC_TEXT_URL] != nullptr ? this->nfc_texts_[NFC_TEXT_URL]->state : "";
  const std::string st = this->nfc_texts_[NFC_TEXT_STATE] != nullptr ? this->nfc_texts_[NFC_TEXT_STATE]->state : "";
  this->nfc_keep_ = mode == bwry22_nfc::MODE_KEEP;
  this->nfc_content_err_.clear();
  uint32_t crc = 0;
  if (this->assigned_) {
    const auto r = bwry22_nfc::build((bwry22_nfc::Mode) mode, this->eui_str_, url, st,
                                     (bwry22_nfc::StateFormat) this->controller_->nfc_state_format(), this->nfc_img_);
    if (r.err == bwry22_nfc::BUILD_OK)
      crc = bwry22_nfc::crc32(this->nfc_img_, bwry22_nfc::IMG_LEN);
    else if (r.err != bwry22_nfc::BUILD_KEEP)
      this->nfc_content_err_ = bwry22_nfc::build_error_str(r);
  }
  if (crc != this->nfc_img_crc_ && crc != 0)
    ESP_LOGI(TAG, "%s: NFC record %08" PRIx32 " (%s) - written once stable for 30 s", this->name_, crc,
             bwry22_nfc::MODE_NAMES[mode < 4 ? mode : 0]);
  else if (!this->nfc_content_err_.empty())
    ESP_LOGW(TAG, "%s: NFC record not written - %s", this->name_, this->nfc_content_err_.c_str());
  this->nfc_img_crc_ = crc;
  this->core_.nfc.set_wanted(crc, millis());
}

/// Publish / withdraw the offer for the radio (policy: stability, min interval, retries) and the status text.
void Bwry22Node::nfc_service_(bool force_status) {
  if (!this->nfc_enabled_ || !this->assigned_)
    return;
  const uint32_t now = millis();
  const uint32_t want = this->nfc_buf_ != nullptr ? this->core_.nfc.offer_crc(now) : 0;
  if (want != this->nfc_published_crc_) {
    this->controller_->publish_nfc(this->idx_, this->nfc_buf_, want ? this->nfc_img_ : nullptr, want);
    this->nfc_published_crc_ = want;
    if (want)
      ESP_LOGI(TAG, "%s: NFC record %08" PRIx32 " offered at the next check-in", this->name_, want);
  }
  if (this->nfc_status_ == nullptr || (!force_status && now - this->nfc_status_ms_ < 1000))
    return;
  this->nfc_status_ms_ = now;
  std::string st = this->core_.nfc.status(now, this->nfc_keep_, this->nfc_content_err_);
  if (this->tap_event_ != nullptr && this->core_.nfc.supported()) {
    const std::string note = this->core_.tap.status_note(this->tap_on_);
    if (!note.empty())
      st += "; " + note;
  }
  if (st.size() > HA_STATE_MAX)
    st.resize(HA_STATE_MAX);
  if (st != this->nfc_status_last_) {
    this->nfc_status_last_ = st;
    this->nfc_status_->publish_state(st);
  }
}

void Bwry22Node::nfc_on_event_(const RadioEvent &e) {
  if (!this->nfc_enabled_)
    return;
  if (e.type == EVT_CHECKIN) {
    this->core_.nfc.on_checkin(e.nfc_tail, e.fw, e.nfc_caps, e.ndef_crc);
    if (e.nfc_tail)
      ESP_LOGD(TAG, "%s: nfc caps=%02x state=%02x tag_crc=%08" PRIx32 " want=%08" PRIx32, this->name_, e.nfc_caps,
               e.nfc_state, e.ndef_crc, this->nfc_img_crc_);
    if (e.action == ACT_NFC && e.status == ST_OK)
      ESP_LOGI(TAG, "%s: NFC record %08" PRIx32 " offered (tag holds %08" PRIx32 ")", this->name_, e.offer_crc,
               e.ndef_crc);
  } else if (e.type == EVT_NFC_DONE) {
    const uint32_t blocks = this->core_.nfc.on_done(e.result, e.nfc_blocks, millis(), e.nfc_detail);
    if (e.result <= bwry22_nfc::RES_UNCHANGED)
      ESP_LOGI(TAG, "%s: NFC_DONE %08" PRIx32 ": %s, %u blocks", this->name_, e.crc,
               bwry22_nfc::result_str(e.result), e.nfc_blocks);
    else
      ESP_LOGW(TAG, "%s: NFC_DONE %08" PRIx32 ": %s (detail 0x%02x)", this->name_, e.crc,
               bwry22_nfc::Policy::error_text(e.result, e.nfc_detail, e.nfc_blocks).c_str(), e.nfc_detail);
    if (blocks || e.result == bwry22_nfc::RES_OK) {
      this->nfc_persist_.magic = bwry22_nfc::PERSIST_MAGIC;
      memcpy(this->nfc_persist_.eui, this->eui_le_, 8);
      this->nfc_persist_.writes += blocks;
      if (e.result == bwry22_nfc::RES_OK)
        this->nfc_persist_.ops++;
      this->nfc_store_();
      if (this->nfc_writes_sensor_ != nullptr)
        this->nfc_writes_sensor_->publish_state(this->nfc_persist_.writes);
    }
  }
  this->nfc_service_(true);
}

// ---- NFC tap event (change nfc-tap-event, display fw >= 0x0008) -------------------------------------
void Bwry22Node::tap_setup_() {
  if (!this->nfc_enabled_)
    return;
  static const bool DEFAULTS[SW_COUNT] = {true, false};  // "NFC tap" on (branch A: ~0 standby cost), feedback off
  for (int k = 0; k < SW_COUNT; k++) {
    NodeSwitch *sw = this->switches_[k];
    bool v = DEFAULTS[k];
    if (sw != nullptr) {
      auto st = sw->get_initial_state_with_restore_mode();
      if (st.has_value())
        v = *st;
      sw->publish_state(v);
    }
    if (k == SW_NFC_TAP)
      this->tap_on_ = v;
    else
      this->tap_feedback_ = v;
  }
}

void Bwry22Node::tap_push_config_() {
  if (!this->assigned_)
    return;
  // nfc: false -> byte 10 stays 0 (the display keeps its release default), no feedback
  const uint8_t cfg = this->nfc_enabled_ ? bwry22_tap::rsp_config(this->tap_on_) : 0;
  this->controller_->set_tap_config(this->idx_, cfg, this->nfc_enabled_ && this->tap_on_ && this->tap_feedback_);
}

void Bwry22Node::on_switch(uint8_t kind, bool state) {
  if (kind == SW_NFC_TAP)
    this->tap_on_ = state;
  else
    this->tap_feedback_ = state;
  if (kind < SW_COUNT && this->switches_[kind] != nullptr)
    this->switches_[kind]->publish_state(state);
  ESP_LOGI(TAG, "%s: NFC tap%s %s (sent with the next reply)", this->name_, kind == SW_NFC_TAP ? "" : " feedback",
           ONOFF(state));
  this->tap_push_config_();
  this->nfc_service_(true);
}

bool Bwry22Node::tap_listen_wanted() const {
  if (!this->assigned_ || !this->nfc_enabled_ || this->tap_event_ == nullptr)
    return false;
  return this->core_.tap.listen_wanted(this->tap_on_, this->core_.fw.installed);
}

void Bwry22Node::tap_on_event_(const RadioEvent &e) {
  if (!this->nfc_enabled_)
    return;
  const uint8_t ev = this->core_.tap.on_checkin(e.nfc_tail, e.fw, e.nfc_caps, e.nfc_state, e.flags, e.tap_count);
  if (e.flags & bwry22_tap::FLAG_TAP)
    ESP_LOGD(TAG, "%s: TAP check-in seq=%u tap_count=%u rsp=%s%s", this->name_, e.seq, e.tap_count,
             e.status == ST_OK ? "ok" : "not sent", e.tap_feedback ? " +feedback LED" : "");
  if (ev == 0 || this->tap_event_ == nullptr)
    return;
  if (ev & bwry22_tap::EV_TAP_LATE) {
    this->taps_++;
    ESP_LOGI(TAG, "%s: NFC tap_late (tap_count %u - the TAP report was not heard)", this->name_, e.tap_count);
    this->tap_event_->trigger("tap_late");
  }
  if (ev & bwry22_tap::EV_TAP) {
    this->taps_++;
    ESP_LOGI(TAG, "%s: NFC tap (tap_count %u)", this->name_, e.tap_count);
    this->tap_event_->trigger("tap");
  }
}

void NodeSwitch::write_state(bool state) { this->node_->on_switch(this->kind_, state); }

// ---- firmware update (v1.1): state machine in the shared core (bwry22_core.h) ---------------------------
void Bwry22Node::fw_wanted(bool on) { this->controller_->set_fw_wanted(this->idx_, on); }

void Bwry22Node::fw_request_(bool on, const char *why) { this->core_.fw.request(*this, this->name_, on, why); }

void Bwry22Node::fw_store_() {
  if (this->assigned_ && this->core_.seen)
    this->controller_->store_fw_state(this->idx_, this->core_.fw.installed, this->core_.fw.ota,
                                      this->core_.fw.failed_version, this->core_.fw.fail_kind);
}

bool Bwry22Node::rollback_active_() const {
  return this->core_.fw.rollback_active(this->controller_->node_firmware_version());
}

void Bwry22Node::publish_rollback_() {
  if (this->rollback_ != nullptr && this->assigned_)
    this->rollback_->publish_state(this->rollback_active_());
}

void Bwry22Node::on_update_install(bool force) {
  if (!this->assigned_) {
    ESP_LOGW(TAG, "%s: free slot - nothing to update", this->name_);
    return;
  }
  if (this->core_.fw.install(*this, this->name_, force, this->core_.seen, this->controller_->has_node_firmware(),
                             this->controller_->node_firmware_version(), millis()) != bwry22_core::INSTALL_OK)
    return;
  this->publish_rollback_();
  this->publish_update_();
}

void Bwry22Node::publish_update_() {
  if (this->update_ == nullptr)
    return;
  static const char *const TITLE = "BWRY 2.2 HA display firmware";
  if (!this->assigned_) {
    this->update_->set(update::UPDATE_STATE_NO_UPDATE, "", "", "BWRY 2.2 HA display firmware (free slot)",
                       "Free slot - pair a display node (Pairing mode or Add node EUI)", false, 0);
    return;
  }
  const bool has = this->controller_->has_node_firmware();
  const uint16_t latest = this->controller_->node_firmware_version();
  const bool known = this->core_.seen || this->core_.fw.cached;
  const bool capable = known && this->core_.fw.installed >= FW_OTA_MIN && (this->core_.fw.ota & OTA_CAPABLE);
  const std::string installed = known ? std::to_string(this->core_.fw.installed) : std::string();
  const std::string latest_full = has ? std::to_string(latest) : installed;
  std::string latest_s = installed;
  std::string summary;
  const char *title = TITLE;
  char buf[200];
  update::UpdateState st = update::UPDATE_STATE_NO_UPDATE;
  if (!known) {
    if (this->core_.fw.requested) {
      st = update::UPDATE_STATE_INSTALLING;
      latest_s = latest_full;
      summary = "Install queued - offered at the node's first check-in (nodes with the A/B bootloader only)";
    } else {
      st = update::UPDATE_STATE_UNKNOWN;
      latest_s.clear();  // never advertise an update for a node whose firmware is unknown
      summary = "Waiting for the first check-in";
    }
  } else if (!has) {
    summary = "No node firmware embedded in the controller build (bwry22: node_firmware:)";
  } else if (!capable) {
    title = "BWRY 2.2 HA display firmware (no OTA bootloader)";
    snprintf(buf, sizeof(buf),
             "fw %04x has no A/B bootloader: radio updates are not possible. Flash the factory image once via SWD "
             "(docs/ota.md).",
             this->core_.fw.installed);
    summary = buf;
  } else if (this->core_.fw.requested || this->core_.fw.reboot_wait) {
    st = update::UPDATE_STATE_INSTALLING;
    latest_s = latest_full;
    summary = this->core_.fw.reboot_wait ? "Stored and verified - node reboots into the new firmware"
              : this->core_.seen         ? "Offered on the next check-in, then downloaded over 802.15.4"
                                    : "Install queued - offered at the node's first check-in after the controller restart";
  } else if (this->rollback_active_()) {
    title = "BWRY 2.2 HA display firmware - ROLLED BACK";
    snprintf(buf, sizeof(buf),
             "Firmware %u did not confirm itself and the node rolled back to %u. It is not offered again; a newer "
             "release embedded in the controller is offered normally.",
             latest, this->core_.fw.installed);
    summary = buf;
  } else if (this->core_.fw.failed_version == latest && latest != this->core_.fw.installed) {
    st = update::UPDATE_STATE_AVAILABLE;
    latest_s = latest_full;
    title = "BWRY 2.2 HA display firmware - update failed";
    summary = "The last attempt failed 3 times and is not retried automatically - press Install to retry";
  } else if ((this->core_.fw.ota & OTA_TRIAL) && this->core_.fw.installed == latest) {
    latest_s = latest_full;
    summary = "Trial boot running - the node confirms the new firmware itself";
  } else if (latest > this->core_.fw.installed) {
    st = update::UPDATE_STATE_AVAILABLE;
    latest_s = latest_full;
    summary = this->core_.seen ? "Signed release embedded in the controller (A/B, rollback protected)"
                          : "Signed release embedded in the controller; installed version as last reported before "
                            "the controller restart";
  } else {
    latest_s = latest_full;
    summary = "Up to date";
  }
  this->update_->set(st, installed, latest_s, title, summary, st == update::UPDATE_STATE_INSTALLING,
                     this->core_.fw.progress);
}

void NodeUpdate::perform(bool force) { this->node_->on_update_install(force); }
void NodeUpdate::check() { this->node_->publish_update_(); }
void NodeUpdate::set(update::UpdateState st, const std::string &installed, const std::string &latest,
                     const char *title, const std::string &summary, bool has_progress, float progress) {
  if (this->has_state() && this->state_ == st && this->update_info_.current_version == installed &&
      this->update_info_.latest_version == latest && this->update_info_.title == title &&
      this->update_info_.summary == summary && this->update_info_.has_progress == has_progress &&
      fabsf(this->update_info_.progress - progress) < 1.0f)
    return;
  this->state_ = st;
  this->update_info_.current_version = installed;
  this->update_info_.latest_version = latest;
  this->update_info_.title = title;
  this->update_info_.summary = summary;
  this->update_info_.has_progress = has_progress;
  this->update_info_.progress = progress;
  this->publish_state();
}

// ================================================================ entities
void NodeNumber::restore() {
  float v;
  this->pref_ = this->make_entity_preference<float>();
  if (!restore_with_legacy(this->pref_, &v, this->legacy_, 3) || std::isnan(v))
    v = this->initial_;
  v = clamp(v, this->traits.get_min_value(), this->traits.get_max_value());
  this->publish_state(v);
  this->node_->on_number(this->kind_, v);
}

void NodeNumber::control(float value) {
  this->publish_state(value);
  this->pref_.save(&value);
  this->node_->on_number(this->kind_, value);
}

struct TextPref {
  uint8_t len;
  char data[BWRY22_TEXT_MAX];
};

void NodeText::restore() {
  TextPref p{};
  this->pref_ = this->make_entity_preference<TextPref>();
  if (restore_with_legacy(this->pref_, &p, this->legacy_, 3) && p.len <= BWRY22_TEXT_MAX)
    this->publish_state(p.data, p.len);
  else
    this->publish_state(this->initial_);
}

void NodeText::store_(const std::string &v) {
  this->publish_state(v);
  TextPref p{};
  p.len = (uint8_t) v.size();
  memcpy(p.data, v.data(), v.size());
  this->pref_.save(&p);
}

void NodeText::control(const std::string &value) {
  this->store_(value.substr(0, BWRY22_TEXT_MAX));
  this->node_->on_content_changed();
}

void NodeText::clear() { this->store_(""); }

void NodeSelect::restore() {
  uint8_t i = this->initial_;
  this->pref_ = this->make_entity_preference<uint8_t>();
  uint8_t saved;
  if (restore_with_legacy(this->pref_, &saved, this->legacy_, 3) && saved < this->size())
    i = saved;
  this->index_ = i;
  this->publish_state((size_t) i);
}

void NodeSelect::reset() {
  this->index_ = this->initial_;
  this->publish_state((size_t) this->index_);
  this->pref_.save(&this->index_);
}

void NodeSelect::control(size_t index) {
  this->index_ = (uint8_t) index;
  this->publish_state(index);
  this->pref_.save(&this->index_);
  this->node_->on_content_changed();
}

struct NfcTextPref {
  uint8_t len;
  char data[bwry22_nfc::URL_MAX];
};

void NfcText::restore() {
  NfcTextPref p{};
  this->pref_ = this->make_entity_preference<NfcTextPref>();
  if (this->pref_.load(&p) && p.len <= bwry22_nfc::URL_MAX)
    this->publish_state(std::string(p.data, p.len));
  else
    this->publish_state(this->initial_);
}

void NfcText::control(const std::string &value) {
  const std::string v = value.substr(0, bwry22_nfc::URL_MAX);
  if (this->has_state() && this->state == v)
    return;  // automations may repeat the same state: no NVS write, no new record
  this->publish_state(v);
  NfcTextPref p{};
  p.len = (uint8_t) v.size();
  memcpy(p.data, v.data(), v.size());
  this->pref_.save(&p);
  this->node_->on_nfc_changed();
}

void NfcSelect::restore() {
  uint8_t i = this->initial_;
  this->pref_ = this->make_entity_preference<uint8_t>();
  uint8_t saved;
  if (this->pref_.load(&saved) && saved < this->size())
    i = saved;
  this->index_ = i;
  this->publish_state((size_t) i);
}

void NfcSelect::control(size_t index) {
  this->index_ = (uint8_t) index;
  this->publish_state(index);
  this->pref_.save(&this->index_);
  this->node_->on_nfc_changed();
}

void NodeButton::press_action() { this->node_->on_button(this->kind_); }

light::LightTraits NodeLedOutput::get_traits() {
  auto traits = light::LightTraits();
  if (this->kind_ == LED_RGB)
    traits.set_supported_color_modes({light::ColorMode::RGB});
  else
    traits.set_supported_color_modes({light::ColorMode::ON_OFF});
  return traits;
}

void NodeLedOutput::write_state(light::LightState *state) { this->node_->on_led_write(this->kind_, state); }

}  // namespace esphome::bwry22

#endif  // USE_ESP32
