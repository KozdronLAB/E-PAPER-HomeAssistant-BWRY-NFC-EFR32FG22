// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Listening-priority scheduler of the BWRY 2.2 HA controller (shared radio core, both modes).
// One RF front-end: a high listening priority starves Wi-Fi (HA disconnects), a low/idle one starves the display
// nodes. Nodes check in on a fixed period, so the controller raises the 802.15.4 listening priority only when needed,
// in this order (owner decisions 2026-12-23 and 2026-12-25, change controller-bridge-mode group 9):
//   1. HIGH, never cut: a running transfer (image / firmware / NFC record offer -> DONE) and the NFC tap listen
//      windows (a >= 120 ms HIGH run at least every 800 ms while a tap-capable display has taps on),
//   2. HIGH, admitted against the budget: a window around each node's predicted check-in (learned from the
//      check-ins by a phase tracker, widened after a missed GRANTED window). Its width adapts to the number of
//      predicted nodes (decision 2026-12-25, group 10): few nodes -> up to +-250 ms, many -> down to +-60 ms, so
//      all prediction windows together take <= ~6 % of the time on average,
//   3. MIDDLE (hunt level, Wi-Fi may preempt it): "hunt" windows while a node has not been heard yet / was lost.
// Budget: HIGH listening of classes 1 (transfer) + 2, plus reply TX outside a HIGH run, <= 25 % of every sliding
// second; prediction windows are planned against 24.4 % (loop-tick quantisation) and cut by a hard guard at 25 %.
// Transfers are exempt (they would fail otherwise) but counted, so predictions wait while one runs.
// Tap listen windows are HIGH but NOT counted against the 25 % (decision 2026-12-25, owner option a): they are short
// (120 ms every <= 800 ms, ~15 % on average) and needed for the tap latency; a prediction stretch that overlaps a tap
// window counts as tap time. While taps listen, all HIGH (budget + tap windows) is kept <= 40 % of every sliding
// second by a second, total cap (prediction windows yield to it, tap windows never). Without taps nothing changes.
// A wide window does not fit 25 % of one second: the per-second caps grow with the adaptive width (one window + its
// switching margin); with many nodes the width is back at +-60 ms and the caps at 25 % / 40 %.
// Loop stalls (another component blocks the ESPHome loop for seconds, e.g. a synchronous HTTP download - production
// 2026-12-25: every dashboard fetch cost one check-in) are covered by StallGuard: a 5 ms timer switches the planned
// edges while the loop is silent.
// Pure logic without ESPHome / ESP-IDF dependencies so it can be tested on the host (tests/test_bwry22_sched.py).
// Stack (incident 2026-12-26, group 10 note): Planner::update() runs in the ESPHome loop task (8 KB stack shared with
// every other component). Its scratch interval arrays (several KB) therefore live in the Planner object, never on the
// stack: the chain update -> admit_ -> fits_ -> timeline_ -> tap_chain -> peak3 -> merge_ivs needed ~8.9 KB of
// stack with local arrays and overflowed the loop task (reboot loop). Keep new arrays out of these functions;
// tests/bwry22_stack_host.cpp and tools/stack_chain.py check the depth.
#pragma once

#include <cstddef>
#include <climits>
#include <cstdint>

#include "bwry22_tap.h"

namespace bwry22_sched {

// = esphome::bwry22::EventType / KZL actions / CHECKIN flags (bwry22.h, docs/protocol-v1.md)
static constexpr uint8_t EV_CHECKIN = 1;
static constexpr uint8_t EV_BLOCK = 2;
static constexpr uint8_t EV_DONE = 3;
static constexpr uint8_t EV_FW_BLOCK = 4;
static constexpr uint8_t EV_FW_DONE = 5;
static constexpr uint8_t EV_NFC_DONE = 6;
static constexpr uint8_t ACT_IMAGE = 1;
static constexpr uint8_t ACT_FIRMWARE = 3;
static constexpr uint8_t ACT_NFC = 4;
static constexpr uint8_t FLAG_TAP = 0x02;

static constexpr int64_t SEC = 1000000LL;
static constexpr int64_t MS = 1000LL;

// ---- prediction windows (decision 2026-12-23: short windows for a known period, widen only after misses) -------
// +-60 ms covers: the controller time stamp is taken in the radio ISR (us), the window edge is switched on the
// loop tick nearest to it (<= 8 ms at the 16 ms ESPHome loop), the node wakes on a fixed-rate BURTC schedule
// (wake times do not accumulate jitter) and its extra work before the CHECKIN TX is <= 31 ms (LFRCO calibration
// every 256 wakes / after 3 degC) + 25 ms (NFC tag read while its CRC is unknown); the phase tracker moves the
// next prediction by only half of such a late check-in.
static constexpr int64_t PRED_HALF_US = 60 * MS;       // narrowest window (many nodes)
static constexpr int64_t PRED_WIDEN_US = 30 * MS;      // + per missed GRANTED window, each side
static constexpr int64_t PRED_HALF_MAX_US = 120 * MS;  // widening limit at the narrow width (240 ms fits 25 %)
// adaptive width (decision 2026-12-25, group 10): the prediction windows of all predicted nodes together may take
// ADAPT_SHARE_PPM of the time on average -> half = share / sum(1 / period) / 2, in [PRED_HALF_US, PRED_HALF_WIDE_US]
// (60 s nodes: 1..8 -> +-250..225 ms, 16 -> +-110 ms, >= 30 -> +-60 ms)
static constexpr int64_t ADAPT_SHARE_PPM = 60000;      // 6 %
static constexpr int64_t PRED_HALF_WIDE_US = 250 * MS;
static constexpr int64_t ADAPT_STEP_US = 10 * MS;      // quantisation (no churn from small period updates)
// phase tracker: an error beyond this is a one-off (LFRCO calibration +31 ms, NFC read +25 ms, early wake after a
// tap up to -100 ms) and moves the prediction only by the clamp, unless the next error has the same sign as well
static constexpr int64_t TRACK_CLAMP_US = 20 * MS;
static constexpr int64_t LOCK_ERR_US = 150 * MS;       // phase tracker: a larger error re-measures the period
static constexpr int64_t MISS_GRACE_US = 20 * MS;      // a window counts as missed this long after its end
static constexpr uint8_t MISSES_MAX = 30;              // stop predicting after this many windows without a check-in
static constexpr uint8_t MISSES_LOST = 3;              // lost after this many missed check-ins: hunt

// ---- hunt windows (MIDDLE priority since decision 2026-12-23) -------------------------------------------------
static constexpr int64_t HUNT_WINDOW_US = 3 * SEC;  // hunt window: 3 s of every C s
static constexpr int64_t HUNT_MAX_US = 24LL * 3600 * SEC;
static constexpr uint8_t HUNT_PERIODS = 19;         // bound: heard within 19 periods (prime cycle, see below)
// full-rate hunt length: 3 x the bound, because a hunt window at MIDDLE priority can lose a check-in to Wi-Fi
static constexpr uint8_t HUNT_FULL_PERIODS = 3 * HUNT_PERIODS;
static constexpr uint8_t HUNT_RARE = 10;            // then only every 10th cycle
static constexpr int64_t HUNT_ROTATE_US = 3600 * SEC;  // rare windows: cycle prime rotated every hour
static constexpr uint16_t INTERVAL_UNKNOWN_S = 3600;  // hunt length for a node whose interval is unknown
static constexpr uint8_t HUNT_PRIMES[4] = {11, 13, 17, 19};

// ---- HIGH budget -----------------------------------------------------------------------------------------------
static constexpr int64_t BUDGET_SPAN_US = SEC;
static constexpr int64_t BUDGET_US = 250 * MS;       // hard cap: 25 % of every sliding second (guard, realised)
static constexpr int64_t PLAN_BUDGET_US = 244 * MS;  // admission target (switching error + one reply TX)
// total cap of all HIGH incl. the tap listen windows (decision 2026-12-25: tap windows outside the 25 % budget,
// budget 25 % + tap windows ~15 % on average -> <= 40 % of every sliding second, only while taps listen)
static constexpr int64_t TOTAL_US = 400 * MS;
// admission target of the total cap: margin for the tap listen windows re-planned around later windows and for tap
// windows that start late (simulation: 128 x 60 s + taps max 400 ms in 1 s with 360 ms, 421 ms with 394 ms)
static constexpr int64_t PLAN_TOTAL_US = 360 * MS;
static constexpr int64_t ADMIT_AHEAD_US = 2 * SEC;  // a prediction window is admitted / cut this long ahead (the
                                                    // tap listen windows before it are planned around it)
static constexpr int64_t TAP_LEN_US = (int64_t) bwry22_tap::LISTEN_WINDOW_MS * MS;  // 120 ms
// gap after a qualifying run: start-to-start <= LISTEN_PERIOD_MS like the former fixed 120-of-800 ms pattern
static constexpr int64_t TAP_GAP_US = (int64_t) (bwry22_tap::LISTEN_PERIOD_MS - bwry22_tap::LISTEN_WINDOW_MS) * MS;
static constexpr int64_t QUAL_MIN_US = 100 * MS;  // realised HIGH run that serves as a tap listen window
// a known run up to 20 ms later than 800 ms after the last realised one needs no extra tap window (switching
// error; the display's tap burst tolerates ~90 ms more, tap.c static asserts)
static constexpr int64_t TAP_SLACK_US = 20 * MS;
static constexpr int64_t TAP_POSTPONE_US = 50 * MS;  // a due tap window waits at most this long for total-cap room
                                                    // (start to start <= 870 ms < ~890 ms the display tolerates)
static constexpr int64_t HEARD_TAIL_US = 10 * MS;  // keep HIGH this long after the check-in was heard
static constexpr int64_t REPLY_US = 3 * MS;        // reply TX (HIGH, ~1.5 ms on air) to a check-in heard outside a HIGH run
static constexpr int64_t TICK_DEFAULT_US = 16 * MS;
// near an edge the controller runs the ESPHome loop continuously (HighFrequencyLoopRequester): edges are then
// switched within ~1-3 ms instead of a 16 ms loop tick, so planned and realised HIGH runs match
static constexpr int64_t FAST_LEAD_US = 6 * MS;  // + two slow tick estimates before an edge
static constexpr int64_t FAST_TICK_US = 4 * MS;  // minimum estimate of a loop iteration in continuous mode
static constexpr int64_t TICK_MIN_US = 1 * MS;
static constexpr int64_t TICK_MAX_US = 60 * MS;

/// Hunt cycle C (s) for a node with this check-in interval: the smallest prime of {11, 13, 17, 19} that does not
/// divide the interval (11*13*17*19 > 3600, so every interval 5..3600 s has one); unknown (0) -> 13.
/// Why: with C not dividing the interval the check-in phase moves by (interval mod C) != 0 s per period, so within
/// C periods it visits every whole-second offset of the cycle and lands in the 3 s window (bound <= C - 1 periods,
/// <= 18 < 19). The old fixed 12 s cycle divides 60 s: a 60 s node in the wrong phase was never heard.
inline uint8_t hunt_cycle_s(uint16_t interval_s) {
  if (interval_s == 0)
    return 13;
  for (uint8_t c : HUNT_PRIMES)
    if (interval_s % c != 0)
      return c;
  return 13;  // not reachable for 5..3600
}

/// Full-rate hunt length for this interval: min(57 x interval, 24 h).
inline int64_t hunt_limit_us(uint16_t interval_s) {
  const int64_t l = (int64_t) HUNT_FULL_PERIODS * (interval_s ? interval_s : INTERVAL_UNKNOWN_S) * SEC;
  return l < HUNT_MAX_US ? l : HUNT_MAX_US;
}

/// Hunt window open at `now` for a node with this interval. since_us = time since the hunt started (boot /
/// assignment / last check-in). After the full-rate limit the window opens only every 10th cycle and the cycle
/// rotates through the primes (a drifting node clock cannot stay in phase with all of them).
inline bool hunt_open(int64_t now, uint16_t interval_s, int64_t since_us) {
  const uint8_t c = hunt_cycle_s(interval_s);
  if (since_us < hunt_limit_us(interval_s))
    return now % (c * SEC) < HUNT_WINDOW_US;
  const int64_t cr = (int64_t) HUNT_PRIMES[(now / HUNT_ROTATE_US) % 4] * SEC;  // prime rotated every hour
  return (now / cr) % HUNT_RARE == 0 && now % cr < HUNT_WINDOW_US;
}

/// State of the prediction window around next_us.
enum : uint8_t { WIN_NONE = 0, WIN_GRANTED = 1, WIN_CUT = 2 };

/// Per-node scheduler state (times in esp_timer microseconds).
struct NodeSched {
  int64_t last_us{0};    // last periodic check-in as heard (0 = never heard)
  int64_t anchor_us{0};  // phase tracker: estimated time of the last periodic check-in
  int64_t next_us{0};
  int64_t period_us{60 * SEC};
  int64_t xfer_until_us{0};
  int64_t assigned_us{0};
  uint16_t last_seq{0};
  uint16_t last_interval{0};
  uint16_t hint_interval{0};  // interval the front knows for this node (entity / bridge table), 0 = unknown
  uint8_t misses{0};          // prediction windows passed without a check-in (granted or cut)
  uint8_t gmiss{0};           // ... of which GRANTED (window was HIGH): widens the window
  uint8_t cut_streak{0};      // consecutive windows cut by the budget: admission priority
  uint8_t win{WIN_NONE};      // the window around next_us
  bool locked{false};         // period measured: phase tracker active
  int8_t big_err{0};          // sign of the last error beyond TRACK_CLAMP_US (0 = none)
  int64_t half_base{PRED_HALF_US};  // adaptive half width set by the Planner (before widening)
};

/// Interval used for the hunt: last reported by the node, else the front's hint, else unknown (0).
inline uint16_t hunt_interval(const NodeSched &s) { return s.last_interval ? s.last_interval : s.hint_interval; }

/// What the scheduler needs from a radio event.
struct Event {
  uint8_t type;
  uint8_t flags;
  uint8_t action;
  bool ok;  // reply sent (ReplyStatus ST_OK)
  uint16_t seq;
  uint16_t interval_s;
  uint16_t new_interval;
};

inline void on_event(NodeSched &s, const Event &e, int64_t now, int64_t clamp = TRACK_CLAMP_US) {
  if (e.type == EV_CHECKIN && (e.flags & FLAG_TAP)) {
    // tap report at a random time: the periodic prediction (last/next/period) stays; only an action it
    // started (image / firmware offered on the tap check-in) keeps the priority up for the transfer
    if (e.action == ACT_IMAGE && e.ok)
      s.xfer_until_us = now + 15 * SEC;
    if (e.action == ACT_FIRMWARE && e.ok)
      s.xfer_until_us = now + 20 * SEC;
    return;
  }
  if (e.type == EV_CHECKIN) {
    const int64_t nominal = (int64_t) (e.new_interval ? e.new_interval : e.interval_s) * SEC;
    const uint16_t dseq = (uint16_t) (e.seq - s.last_seq);
    const bool cont = s.last_us != 0 && e.new_interval == 0 && dseq >= 1 && dseq <= 10 && e.interval_s == s.last_interval;
    if (cont) {
      const int64_t pred = s.anchor_us + (int64_t) dseq * s.period_us;
      const int64_t err = now - pred;
      if (s.locked && err >= -LOCK_ERR_US && err <= LOCK_ERR_US) {
        // phase tracker: half of the error into the phase, a quarter (per period) into the period. A single large
        // error (extra node work before the TX, early wake after a tap) is clamped to TRACK_CLAMP_US, so it moves the
        // next prediction by <= 15 ms; two in a row with the same sign are a real step and count in full.
        const int8_t sg = err > clamp ? 1 : (err < -clamp ? -1 : 0);
        int64_t e2 = err;
        if (sg != 0 && sg != s.big_err)
          e2 = sg > 0 ? clamp : -clamp;
        s.big_err = sg;
        s.anchor_us = pred + e2 / 2;
        const int64_t per = s.period_us + e2 / (4 * (int64_t) dseq);
        if (per > nominal * 9 / 10 && per < nominal * 11 / 10)
          s.period_us = per;
      } else {
        const int64_t per = (now - s.last_us) / dseq;
        // accept a measured period within 10 % of nominal (node RC clock drift)
        const bool ok = per > nominal * 9 / 10 && per < nominal * 11 / 10;
        s.period_us = ok ? per : nominal;
        s.anchor_us = now;
        s.locked = ok;
        s.big_err = 0;
      }
    } else {
      s.period_us = nominal;
      s.anchor_us = now;
      s.locked = false;
      s.big_err = 0;
    }
    s.last_us = now;
    s.last_seq = e.seq;
    s.last_interval = e.interval_s;
    s.next_us = s.anchor_us + s.period_us;
    s.misses = 0;
    s.gmiss = 0;
    s.cut_streak = 0;
    s.win = WIN_NONE;
    if (e.action == ACT_IMAGE && e.ok)
      s.xfer_until_us = now + 15 * SEC;  // offer sent: stay prioritised until DONE (transfer < 1 s)
    if (e.action == ACT_FIRMWARE && e.ok)
      s.xfer_until_us = now + 20 * SEC;  // firmware offer: prioritised until FW_DONE (~60 KB, ~10 s)
    if (e.action == ACT_NFC && e.ok)
      s.xfer_until_us = now + 5 * SEC;  // NFC record: 2 blocks + tag write (~0.2 s) until NFC_DONE
  } else if (e.type == EV_BLOCK) {
    s.xfer_until_us = now + 3 * SEC;
  } else if (e.type == EV_FW_BLOCK) {
    s.xfer_until_us = now + 5 * SEC;  // progress events every 4 KiB (+ flash page erases on the node)
  } else if (e.type == EV_DONE || e.type == EV_FW_DONE || e.type == EV_NFC_DONE) {
    s.xfer_until_us = 0;
  }
}

/// Half width of the prediction window: adaptive base (+-60..250 ms), +30 ms per missed GRANTED window, at most
/// +-120 ms or the base if that is wider.
inline int64_t pred_half(const NodeSched &s) {
  const int64_t mx = s.half_base > PRED_HALF_MAX_US ? s.half_base : PRED_HALF_MAX_US;
  const int64_t h = s.half_base + PRED_WIDEN_US * s.gmiss;
  return h < mx ? h : mx;
}

/// Adaptive half width for prediction windows: rate_uhz = sum over the predicted nodes of 1e12 / period_us (their
/// check-in rate in micro-Hz). All windows together take ADAPT_SHARE_PPM of the time on average.
inline int64_t adaptive_half(int64_t rate_uhz) {
  if (rate_uhz <= 0)
    return PRED_HALF_WIDE_US;
  int64_t h = ADAPT_SHARE_PPM * 1000000LL / rate_uhz / 2;
  h = h / ADAPT_STEP_US * ADAPT_STEP_US;
  return h < PRED_HALF_US ? PRED_HALF_US : (h > PRED_HALF_WIDE_US ? PRED_HALF_WIDE_US : h);
}

inline bool predicting(const NodeSched &s) { return s.last_us != 0 && s.misses < MISSES_MAX; }

/// Advance the prediction past windows that ended without a check-in. A granted window that missed widens the
/// next one (clock drift); a window cut by the budget does not, it raises the node's admission priority instead.
inline void advance(NodeSched &s, int64_t now) {
  if (s.last_us == 0)
    return;
  while (s.misses < MISSES_MAX && now > s.next_us + pred_half(s) + MISS_GRACE_US) {
    if (s.win == WIN_GRANTED) {
      if (s.gmiss < 250)
        s.gmiss++;
      s.cut_streak = 0;
    } else if (s.win == WIN_CUT && s.cut_streak < 250) {
      s.cut_streak++;
    }
    s.next_us += s.period_us;
    s.misses++;
    s.win = WIN_NONE;
  }
}

/// Inside the node's prediction window (call advance() first).
inline bool in_window(const NodeSched &s, int64_t now) {
  const int64_t h = pred_half(s);
  return predicting(s) && now >= s.next_us - h && now <= s.next_us + h;
}

/// Hunt (MIDDLE priority) wanted: lost for MISSES_LOST periods (full rate for min(57 periods, 24 h) after the last
/// check-in, then rarely) or never heard since boot / assignment.
inline bool hunt_wants(const NodeSched &s, int64_t now) {
  if (s.last_us != 0)
    return s.misses >= MISSES_LOST && hunt_open(now, hunt_interval(s), now - s.last_us);
  return hunt_open(now, hunt_interval(s), now - s.assigned_us);
}

/// Raw demand of one node without the budget (any class): transfer, prediction window or hunt window.
inline bool node_wants(NodeSched &s, int64_t now) {
  if (s.xfer_until_us > now)
    return true;
  advance(s, now);
  return in_window(s, now) || hunt_wants(s, now);
}

/// Pairing mode: hunt windows for unknown nodes (interval unknown -> 13 s cycle, hunt level).
inline bool pairing_wants(int64_t now) { return hunt_open(now, 0, 0); }

// ---- interval arithmetic of the budget --------------------------------------------------------------------------
struct Iv {
  int64_t s;
  int64_t e;
};

/// Sort by start and merge overlapping / touching intervals in place; returns the new count.
inline int merge_ivs(Iv *v, int n) {
  for (int i = 1; i < n; i++) {
    const Iv x = v[i];
    int j = i - 1;
    while (j >= 0 && v[j].s > x.s) {
      v[j + 1] = v[j];
      j--;
    }
    v[j + 1] = x;
  }
  int m = 0;
  for (int i = 0; i < n; i++) {
    if (v[i].e <= v[i].s)
      continue;
    if (m > 0 && v[i].s <= v[m - 1].e) {
      if (v[i].e > v[m - 1].e)
        v[m - 1].e = v[i].e;
    } else {
      v[m++] = v[i];
    }
  }
  return m;
}

/// Time covered by the merged intervals inside (a, b].
inline int64_t covered(const Iv *v, int n, int64_t a, int64_t b) {
  int64_t sum = 0;
  for (int i = 0; i < n; i++) {
    const int64_t s = v[i].s > a ? v[i].s : a;
    const int64_t e = v[i].e < b ? v[i].e : b;
    if (e > s)
      sum += e - s;
  }
  return sum;
}

/// Largest sliding-second load of the merged intervals over all window ends t in [from, to]. The maximum of a
/// sliding window over a union of intervals is reached where the window end meets an interval end or the window
/// start meets an interval start, so only those points (and the range ends) are evaluated.
inline int64_t max_load(const Iv *v, int n, int64_t from, int64_t to) {
  int64_t m = covered(v, n, from - BUDGET_SPAN_US, from);
  const int64_t l = covered(v, n, to - BUDGET_SPAN_US, to);
  if (l > m)
    m = l;
  for (int i = 0; i < n; i++) {
    const int64_t c[2] = {v[i].e, v[i].s + BUDGET_SPAN_US};
    for (int64_t t : c) {
      if (t < from || t > to)
        continue;
      const int64_t x = covered(v, n, t - BUDGET_SPAN_US, t);
      if (x > m)
        m = x;
    }
  }
  return m;
}

enum Level : uint8_t { LEVEL_BASE = 0, LEVEL_HUNT = 1, LEVEL_HIGH = 2 };

/// Scratch size of peak3() / tap_chain() (intervals).
static constexpr int PEAK_SCRATCH_N = 128;

/// Largest sliding-second load of the union of a, b and c over the window ends in [from, to]. u = scratch of
/// PEAK_SCRATCH_N intervals (owned by the caller: no large arrays on the loop-task stack).
inline int64_t peak3(const Iv *a, int na, const Iv *b, int nb, const Iv *c, int nc, int64_t from, int64_t to, Iv *u) {
  static constexpr int MAXU = PEAK_SCRATCH_N;
  int n = 0;
  for (int i = 0; i < na && n < MAXU; i++)
    if (a[i].e > from - BUDGET_SPAN_US && a[i].s < to)
      u[n++] = a[i];
  for (int i = 0; i < nb && n < MAXU; i++)
    if (b[i].e > from - BUDGET_SPAN_US && b[i].s < to)
      u[n++] = b[i];
  for (int i = 0; i < nc && n < MAXU; i++)
    u[n++] = c[i];
  n = merge_ivs(u, n);
  return max_load(u, n, from, to);
}

/// Tap listen windows planned around the known runs (since decision 2026-12-25 outside the 25 % budget, inside the
/// 40 % total cap).
/// A run of >= TAP_LEN_US serves as a tap listen window; consecutive ones must start <= TAP_LEN_US + TAP_GAP_US
/// (800 ms, + slack for the switching error) apart. A gap of G > 800 ms between two known runs gets
/// ceil(G / 800) - 1 tap windows, evenly spaced and shifted as a group to where the sliding-second load around them
/// is lowest (two runs of 120 ms per second fill 24 % already, so a third one must stay >= ~1 s away); after the
/// last known run they follow lazily every 800 ms. v = merged planned runs (sorted), a0 = start of the last
/// realised tap-capable 120 ms stretch. Returns the number of tap windows written to out (in time order).
/// scratch = PEAK_SCRATCH_N intervals for peak3().
inline int tap_chain(const Iv *v, int n, int64_t a0, int64_t now, int64_t horizon, Iv *out, int cap,
                     int64_t slack, Iv *scratch) {
  static constexpr int64_t P = TAP_LEN_US + TAP_GAP_US;
  static constexpr int MAX_GROUP = 8;
  static constexpr int SHIFTS = 8;
  const int64_t pp = P + slack;
  int k = 0;
  int64_t prev = a0;
  for (int i = 0; i <= n && k < cap; i++) {
    int64_t nxt = horizon;
    if (i < n) {
      if (v[i].e - v[i].s < TAP_LEN_US || v[i].e - TAP_LEN_US <= prev)
        continue;  // too short to serve / already behind the last tap-capable stretch
      nxt = v[i].s;
    }
    if (i == n) {
      for (int64_t t = prev + P; t < horizon && k < cap; t += P) {
        const int64_t ts = t < now ? now : t;
        out[k++] = Iv{ts, ts + TAP_LEN_US};
        t = ts;
      }
    } else if (nxt > prev + pp && nxt > now) {  // a run already started needs none
      const int64_t g = nxt - prev;
      int m = (int) ((g + P - 1) / P - 1);  // taps needed in this gap
      if (m > MAX_GROUP)
        m = MAX_GROUP;
      const int64_t sg = g / (m + 1);
      // group shift d: first tap <= pp after prev, next run <= pp after the last tap, not before now
      int64_t dmin = sg - pp, dmax = pp - sg;
      if (now - prev - sg > dmin)
        dmin = now - prev - sg;
      Iv c[MAX_GROUP];
      int64_t best = -1, best_d = 0;
      for (int q = 0; q <= SHIFTS; q++) {
        const int64_t d = dmin > dmax ? 0 : dmin + (dmax - dmin) * q / SHIFTS;
        for (int j = 0; j < m; j++) {
          int64_t t = prev + sg * (j + 1) + d;
          t = t < now ? now : t;
          c[j] = Iv{t, t + TAP_LEN_US};
        }
        const int64_t pk = peak3(v, n, out, k, c, m, c[0].s, c[m - 1].e + BUDGET_SPAN_US, scratch);
        if (best < 0 || pk <= best + MS) {  // ties (within 1 ms): the later shift (lazier, may merge with the run)
          best = pk;
          best_d = d;
        }
        if (dmin > dmax)
          break;
      }
      for (int j = 0; j < m && k < cap; j++) {
        int64_t t = prev + sg * (j + 1) + best_d;
        t = t < now ? now : t;
        out[k++] = Iv{t, t + TAP_LEN_US};
      }
    }
    if (i < n)
      prev = v[i].e - TAP_LEN_US;
  }
  return k;
}

/// Listening level of the whole controller from the per-node states: decides which prediction windows get HIGH
/// (admission against the sliding budget and the total cap, fairness by cut streak), plans the tap listen windows
/// around them and accounts the realised HIGH time (all HIGH and the budgeted part = HIGH outside tap windows).
class Planner {
 public:
  static constexpr int PAST_N = 40;
  static constexpr int RESV_N = 32;
  static constexpr int CAND_N = 16;
  static constexpr int TAPS_N = 8;
  enum : uint8_t { RES_PRED = 1, RES_TAP = 2 };
  struct Resv {
    int64_t s;
    int64_t e;
    int64_t firm_e;  // prediction without taps: planned only up to the predicted check-in + tail (rest best effort)
    int16_t node;
    uint8_t kind;
  };
  struct Stats {
    uint32_t granted{0};     // prediction windows admitted
    uint32_t cut{0};         // ... cut by the budget (incl. preempted / guard)
    uint32_t guard{0};       // ... of which cut by the hard guard while open
    uint32_t tap_trim{0};    // tap listen windows started without fitting the total cap (postponed too long)
    uint32_t reply_low{0};   // replies to check-ins heard outside HIGH sent at the hunt level (budget full)
    uint32_t in_window{0};   // periodic check-ins heard inside a HIGH run
    uint32_t outside{0};     // ... heard outside (base / hunt level)
    int32_t off_min_us{0};   // check-in time - prediction (locked nodes)
    int32_t off_max_us{0};
    bool off_any{false};
    int64_t high_us{0};      // realised HIGH time (all)
    int64_t budget_us{0};    // ... of which counted against the 25 % budget (outside tap listen windows)
    int64_t span_us{0};      // time covered by the stats
    int64_t max_load_us{0};  // largest realised HIGH time in one sliding second (all, incl. tap windows)
    int64_t max_budget_us{0};  // largest realised budgeted HIGH time in one sliding second
    int64_t half_us{0};        // adaptive half width of the prediction windows (last tick)
    int64_t stall_us{0};       // HIGH realised by the stall guard while the loop was silent
    uint32_t shrunk{0};        // wide windows shrunk to +-60 ms to make room for another one
  };
  /// Window handed to the stall guard (bwry22_sched::StallGuard): firm = planned run (reservation / transfer),
  /// else a provisional prediction window not admitted yet (the guard admits it against its own budget).
  struct ArmedWin {
    int64_t s;
    int64_t e;
    bool firm;
    bool tap;     // tap listen window (outside the budget)
    int64_t fe;   // planned part ends here (prediction: check-in + tail); the rest only while the cap has room
  };
  static constexpr int ARMED_N = 24;
  static constexpr int64_t ARM_HORIZON_US = 15 * SEC;  // a loop stall longer than this misses windows (rare)

  /// One loop tick. used(i) = entry i holds a node. Returns the listening level until the next tick.
  template <typename UsedFn>
  Level update(int64_t now, NodeSched *nodes, int n, UsedFn used, bool tap_wanted, bool pairing) {
    if (this->last_tick_ != 0) {
      const int64_t dt = now - this->last_tick_;
      if (this->high_)
        this->stats_.high_us += dt;
      if (this->bhigh_)
        this->stats_.budget_us += dt;
      this->stats_.span_us += dt;
      int64_t *ring = this->fast_ ? this->fticks_ : this->ticks_;  // continuous / normal loop tick
      ring[(this->fast_ ? this->ftick_i_++ : this->tick_i_++) % 8] = dt;
      int64_t m = 0;
      for (int k = 0; k < 8; k++)
        m = ring[k] > m ? ring[k] : m;
      m = m < TICK_MIN_US ? TICK_MIN_US : (m > TICK_MAX_US ? TICK_MAX_US : m);
      if (this->fast_)
        this->fast_est_ = m > FAST_TICK_US ? m : FAST_TICK_US;
      else
        this->tick_est_ = m;
    }
    this->last_tick_ = now;
    if (tap_wanted && !this->tap_wanted_) {
      this->qual_start_ = now - TAP_LEN_US - TAP_GAP_US;  // taps switched on: first window now
      this->gen_++;
    }
    this->tap_wanted_ = tap_wanted;
    // adaptive width of the prediction windows from the check-in rate of all predicted nodes, and the per-second
    // caps that let one such window be realised in full (with many nodes: +-60 ms, 25 % / 40 % as before)
    {
      int64_t rate = 0;
      for (int i = 0; i < n; i++)
        if (used(i) && predicting(nodes[i]) && nodes[i].period_us > 0)
          rate += 1000000000000LL / nodes[i].period_us;
      this->half_ = this->adaptive_ ? adaptive_half(rate) : PRED_HALF_US;
      for (int i = 0; i < n; i++)
        nodes[i].half_base = this->half_;
      const int64_t one = 2 * this->half_ + 16 * MS;  // one window + switching margin
      this->plan_b_ = one > PLAN_BUDGET_US ? one : PLAN_BUDGET_US;
      this->cap_b_ = this->plan_b_ + (BUDGET_US - PLAN_BUDGET_US);
      const int64_t onet = one + TAP_LEN_US + 40 * MS;  // + one tap listen window in the same second
      this->plan_t_ = onet > PLAN_TOTAL_US ? onet : PLAN_TOTAL_US;
      this->cap_t_ = this->plan_t_ + (TOTAL_US - PLAN_TOTAL_US);
      this->stats_.half_us = this->half_;
    }
    // edges are switched on the first tick at / after them (the loop runs continuously close to an edge); an end
    // in continuous mode on the tick nearest to it
    const int64_t h = 0;
    const int64_t eh = this->fast_ ? this->fast_est_ / 4 : 0;
    const int nr0 = this->nr_;
    this->expire_(now, eh);
    this->note_qual_(now);
    bool must = false;
    bool hunt = pairing && pairing_wants(now);
    int cand[CAND_N];
    int nc = 0;
    for (int i = 0; i < n; i++) {
      if (!used(i))
        continue;
      NodeSched &s = nodes[i];
      if (s.xfer_until_us > now)
        must = true;
      advance(s, now);
      if (!hunt && hunt_wants(s, now))
        hunt = true;
      if (predicting(s) && s.win == WIN_NONE && s.next_us - pred_half(s) <= now + ADMIT_AHEAD_US && nc < CAND_N)
        cand[nc++] = i;
    }
    // admission: longest cut streak first, then the earliest window
    for (int a = 1; a < nc; a++) {
      const int x = cand[a];
      int b = a - 1;
      while (b >= 0 && better_(nodes[x], nodes[cand[b]])) {
        cand[b + 1] = cand[b];
        b--;
      }
      cand[b + 1] = x;
    }
    for (int a = 0; a < nc; a++)
      this->admit_(now, nodes, cand[a]);
    // tap listen window due (planned around the known runs)
    int64_t next_edge = INT64_MAX;
    if (tap_wanted) {
      bool covered_now = false;
      for (int r = 0; r < this->nr_; r++)
        if (this->resv_[r].s - h <= now && now < this->resv_[r].e - eh &&
            this->resv_[r].e - this->resv_[r].s >= TAP_LEN_US)
          covered_now = true;
      if (!covered_now) {
        // next tap listen window of the plan (cached: recomputed only when the runs / reservations changed)
        if (this->chain_gen_ != this->gen_ || this->chain_at_ < 0) {
          Iv *v = this->fit0_;  // PAST_N + RESV_N + 1 <= FIT_N; fits_() is not active here
          Iv taps[1];
          const int nv = this->plan_runs_(now, v, nullptr, nullptr, 0);
          this->chain_at_ = tap_chain(v, nv, this->qual_start_, now, now + 2 * BUDGET_SPAN_US, taps, 1, TAP_SLACK_US,
                                      this->peak_) == 1
                                ? taps[0].s
                                : INT64_MAX;
          this->chain_gen_ = this->gen_;
        }
        if (this->chain_at_ != INT64_MAX) {
          if (this->chain_at_ <= now + h) {
            // due: start it once the whole window fits the total cap of the realised sliding second (the past
            // runs slide out), at most TAP_POSTPONE_US late (then it starts anyway: tap windows are never cut)
            if (this->tap_due_ == 0)
              this->tap_due_ = now;
            const bool fits = this->total_load_(now + TAP_LEN_US - BUDGET_SPAN_US, now) + TAP_LEN_US +
                                  this->fast_est_ / 4 <=
                              this->cap_t_ - REPLY_US;
            if (fits || now - this->tap_due_ >= TAP_POSTPONE_US) {
              this->add_resv_(now, now + TAP_LEN_US, now + TAP_LEN_US, -1, RES_TAP);
              this->tap_due_ = 0;
              if (!fits)
                this->stats_.tap_trim++;
            } else {
              next_edge = now;  // re-check on the next (fast) tick
            }
          } else {
            next_edge = this->chain_at_;
            this->tap_due_ = 0;
          }
        }
      } else {
        this->tap_due_ = 0;
      }
    }
    if (this->nr_ != nr0)
      this->gen_++;
    bool pred_on = false, tap_on = false;
    for (int r = 0; r < this->nr_; r++) {
      const Resv &x = this->resv_[r];
      if (x.s - h <= now && now < x.e - eh) {
        if (x.kind == RES_TAP)
          tap_on = true;
        else
          pred_on = true;
      }
    }
    // continuous loop while an edge is close (or the budget is nearly used up, so the guard stops in time)
    for (int r = 0; r < this->nr_; r++) {
      const Resv &x = this->resv_[r];
      const int64_t edge = x.s - h > now ? x.s : x.e;
      next_edge = edge < next_edge ? edge : next_edge;
    }
    bool fast = next_edge - now <= 2 * this->tick_est_ + FAST_LEAD_US;
    if (pred_on && !must) {
      // hard guard: the realised budgeted HIGH time of the sliding second ending at the next tick stays <= 25 %
      // and all HIGH (incl. tap windows) <= 40 % (minus one reply TX that may still be accounted): prediction
      // windows are cut (tap windows never: outside the budget, started only when they fit the total cap)
      const int64_t limit = this->cap_b_ - REPLY_US;
      const int64_t tlimit = this->cap_t_ - REPLY_US;
      const int64_t base = this->load_(now - BUDGET_SPAN_US, now);
      const int64_t tbase = this->total_load_(now - BUDGET_SPAN_US, now);
      if ((!tap_on && base + this->tick_est_ + FAST_LEAD_US > limit) || tbase + this->tick_est_ + FAST_LEAD_US > tlimit)
        fast = true;
      const int64_t t = fast ? this->fast_est_ : this->tick_est_;
      // a prediction stretch inside a tap listen window counts as tap time: only the total cap applies there
      const bool over_total = this->total_load_(now + t - BUDGET_SPAN_US, now) + t > tlimit;
      if ((!tap_on && this->load_(now + t - BUDGET_SPAN_US, now) + t > limit) || over_total) {
        for (int r = 0; r < this->nr_;) {
          Resv &x = this->resv_[r];
          if (x.kind == RES_PRED && x.s - h <= now) {
            if (x.node >= 0 && x.node < n && nodes[x.node].win == WIN_GRANTED) {
              nodes[x.node].win = WIN_CUT;
              this->stats_.cut++;
              this->stats_.guard++;
            }
            if (this->tap_wanted_ && !over_total && x.e - x.s >= TAP_LEN_US && now < x.s + TAP_LEN_US) {
              // over the budget only: the window was planned (total cap) as a tap listen window - its first 120 ms
              // continue as one, outside the budget (decision 2026-12-25), so the planned tap chain stays intact
              x.kind = RES_TAP;
              x.node = -1;
              x.e = x.s + TAP_LEN_US;
              x.firm_e = x.e;
              tap_on = true;
              r++;
              continue;
            }
            this->resv_[r] = this->resv_[--this->nr_];
          } else {
            r++;
          }
        }
        pred_on = false;
        this->gen_++;
      }
    }
    this->fast_ = fast;
    // room for a reply TX at HIGH to a check-in heard outside the windows (and one more) until the next tick:
    // conservative - the realised last second + everything planned for the next one + 2 replies, against the budget
    // (prediction windows only) and against the total cap (+ the tap windows, + one more tap window)
    {
      int64_t ahead = 0, tahead = 0;
      bool qual_ahead = false;
      for (int r = 0; r < this->nr_; r++) {
        const Resv &x = this->resv_[r];
        const int64_t a = x.s > now ? x.s : now, b = x.e < now + BUDGET_SPAN_US ? x.e : now + BUDGET_SPAN_US;
        if (b > a) {
          tahead += b - a;
          if (x.kind == RES_PRED)
            ahead += b - a;
        }
        // a planned run that serves as the next tap listen window (no extra tap window before it)
        qual_ahead = qual_ahead || (x.e - x.s >= TAP_LEN_US &&
                                    x.s <= this->qual_start_ + TAP_LEN_US + TAP_GAP_US + TAP_SLACK_US);
      }
      if (tap_wanted && !qual_ahead)
        tahead += TAP_LEN_US;
      this->reply_room_ = this->load_(now - BUDGET_SPAN_US, now) + ahead + 2 * REPLY_US <= this->cap_b_ &&
                          this->total_load_(now - BUDGET_SPAN_US, now) + tahead + 2 * REPLY_US <= this->cap_t_;
    }
    const bool high = must || tap_on || pred_on;
    // budgeted HIGH: transfer or a prediction window outside a tap listen window (decision 2026-12-25)
    const bool bhigh = must || (pred_on && !tap_on);
    if (high && !this->high_)
      this->run_s_ = now;
    if (!high && this->high_)
      this->end_run_(now);
    this->high_ = high;
    if (bhigh && !this->bhigh_)
      this->brun_s_ = now;
    if (!bhigh && this->bhigh_)
      this->push_ring_(this->bpast_, this->nbp_, this->brun_s_, now);
    this->bhigh_ = bhigh;
    if (high) {
      const int64_t l = this->total_load_(now - BUDGET_SPAN_US, now);
      if (l > this->stats_.max_load_us)
        this->stats_.max_load_us = l;
      const int64_t b = this->load_(now - BUDGET_SPAN_US, now);
      if (b > this->stats_.max_budget_us)
        this->stats_.max_budget_us = b;
    }
    if (this->arm_)
      this->build_armed_(now, nodes, n, used, must);
    return high ? LEVEL_HIGH : (hunt ? LEVEL_HUNT : LEVEL_BASE);
  }

  /// Keep a list of the planned / provisional windows of the next ARM_HORIZON_US for the stall guard (armed()).
  void set_arm(bool on) { this->arm_ = on; }
  /// Group 10 window improvements on (default: adaptive width, shrinking wide windows before a cut, phase tracker
  /// clamp); off = group 9 behaviour (fixed +-60 ms, 25 % / 40 % caps, no clamp) - host comparison only.
  void set_adaptive(bool on) { this->adaptive_ = on; }
  int armed(const ArmedWin **w) const {
    *w = this->armed_;
    return this->n_armed_;
  }
  /// Start of the last realised tap-capable stretch (the stall guard continues the tap listen windows from it).
  int64_t tap_last() const { return this->qual_start_; }
  bool tap_wanted() const { return this->tap_wanted_; }
  int64_t half() const { return this->half_; }
  int64_t cap_budget() const { return this->cap_b_; }
  int64_t cap_total() const { return this->cap_t_; }
  /// HIGH runs realised by the stall guard while the loop was silent: accounted like own runs (all HIGH; budget
  /// unless b[i] = false: a tap listen window of the guard).
  void note_runs(const Iv *v, const bool *b, int n) {
    for (int i = 0; i < n; i++) {
      if (v[i].e <= v[i].s)
        continue;
      this->push_past_(v[i].s, v[i].e);
      if (b[i])
        this->push_ring_(this->bpast_, this->nbp_, v[i].s, v[i].e);
      this->stats_.stall_us += v[i].e - v[i].s;
      if (v[i].e - v[i].s >= QUAL_MIN_US) {
        const int64_t q = v[i].e - TAP_LEN_US > v[i].s ? v[i].e - TAP_LEN_US : v[i].s;
        if (q > this->qual_start_)
          this->qual_start_ = q;
      }
    }
  }

  /// A radio event of entry idx (t = time stamp of the reception). Updates the node state (bwry22_sched::on_event)
  /// and, for a periodic check-in, releases the rest of its prediction window. Returns true when the reply to a
  /// check-in heard outside a HIGH run went out at HIGH (reply_room() at the last tick) and was counted.
  bool on_event(NodeSched *nodes, int idx, const Event &e, int64_t t) {
    bool counted = false;
    NodeSched &s = nodes[idx];
    const bool periodic = e.type == EV_CHECKIN && !(e.flags & FLAG_TAP);
    if (periodic && s.locked && s.last_us != 0) {
      int64_t off = t - s.next_us;
      while (off > s.period_us / 2)
        off -= s.period_us;
      if (off > -LOCK_ERR_US && off < LOCK_ERR_US) {
        const int32_t o = (int32_t) off;
        if (!this->stats_.off_any || o < this->stats_.off_min_us)
          this->stats_.off_min_us = o;
        if (!this->stats_.off_any || o > this->stats_.off_max_us)
          this->stats_.off_max_us = o;
        this->stats_.off_any = true;
      }
    }
    if (e.type == EV_CHECKIN) {
      if (this->high_) {
        this->stats_.in_window += periodic ? 1 : 0;
      } else {
        this->stats_.outside += periodic ? 1 : 0;
        if (e.ok && this->reply_room_) {
          // the reply went out at HIGH (tx priority): count it (budget and total); no room left -> the next
          // replies go out at the hunt level (reply_room() false) until the sliding second has room again
          this->push_past_(t, t + REPLY_US);
          this->push_ring_(this->bpast_, this->nbp_, t, t + REPLY_US);
          counted = true;
          this->reply_room_ =
              this->load_(t + REPLY_US - BUDGET_SPAN_US, t + REPLY_US) + 2 * REPLY_US <= this->cap_b_ &&
              this->total_load_(t + REPLY_US - BUDGET_SPAN_US, t + REPLY_US) + 2 * REPLY_US <= this->cap_t_;
        } else if (e.ok) {
          this->stats_.reply_low++;
        }
      }
    }
    bwry22_sched::on_event(s, e, t, this->adaptive_ ? TRACK_CLAMP_US : LOCK_ERR_US);
    this->gen_++;
    if (!periodic)
      return counted;
    Iv tap_rest{0, 0};
    for (int r = 0; r < this->nr_;) {
      Resv &x = this->resv_[r];
      if (x.kind == RES_PRED && x.node == idx) {
        if (x.s > t + HEARD_TAIL_US) {
          this->resv_[r] = this->resv_[--this->nr_];  // heard before its window: not needed
          continue;
        }
        const int64_t ne = t + HEARD_TAIL_US;
        // keep the run long enough to serve as the tap listen window it was planned as: from now on the first
        // 120 ms of the window are a tap listen window (outside the budget, decision 2026-12-25; the stretch
        // already realised stays counted as budgeted)
        if (this->tap_wanted_ && ne < x.s + TAP_LEN_US && ne < x.e)
          tap_rest = Iv{x.s, (x.s + TAP_LEN_US < x.e ? x.s + TAP_LEN_US : x.e)};
        if (ne < x.e)
          x.e = ne;
        if (x.firm_e > x.e)
          x.firm_e = x.e;
      }
      r++;
    }
    if (tap_rest.e > tap_rest.s)
      this->add_resv_(tap_rest.s, tap_rest.e, tap_rest.e, -1, RES_TAP);
    return counted;
  }

  /// Entry idx freed / reassigned: forget its reservation.
  void drop_node(int idx) {
    this->gen_++;
    for (int r = 0; r < this->nr_;) {
      if (this->resv_[r].kind == RES_PRED && this->resv_[r].node == idx)
        this->resv_[r] = this->resv_[--this->nr_];
      else
        r++;
    }
  }

  bool high() const { return this->high_; }
  /// The current HIGH run counts against the 25 % budget (transfer / prediction window outside tap windows).
  bool budgeted() const { return this->bhigh_; }
  /// Run the ESPHome loop continuously until the next tick (an edge is due within one normal loop tick).
  bool fast() const { return this->fast_; }
  /// A reply to a check-in heard outside a HIGH run may go out at HIGH (else at the hunt level).
  bool reply_room() const { return this->reply_room_; }
  int64_t tick_est() const { return this->tick_est_; }
  /// Realised budgeted HIGH time in (t - 1 s, t] (t <= last tick).
  int64_t load(int64_t t) const { return this->load_(t - BUDGET_SPAN_US, t); }
  /// Realised HIGH time incl. tap listen windows in (t - 1 s, t].
  int64_t total_load(int64_t t) const { return this->total_load_(t - BUDGET_SPAN_US, t); }
  /// Statistics since the last call (log line).
  Stats take_stats() {
    Stats s = this->stats_;
    this->stats_ = Stats{};
    return s;
  }

 protected:
  template <typename UsedFn> void build_armed_(int64_t now, NodeSched *nodes, int n, UsedFn used, bool must) {
    int k = 0;
    if (must) {
      int64_t until = now;
      for (int i = 0; i < n; i++)
        if (used(i) && nodes[i].xfer_until_us > until)
          until = nodes[i].xfer_until_us;
      this->armed_[k++] = ArmedWin{now, until, true, false, until};
    }
    // tap listen windows are not handed over: the guard runs its own 800 ms tap cycle from tap_last() (a planned tap
    // window and the guard's own one would both be realised)
    for (int r = 0; r < this->nr_ && k < ARMED_N; r++)
      if (this->resv_[r].kind != RES_TAP)
        this->armed_[k++] = ArmedWin{this->resv_[r].s, this->resv_[r].e, true, false, this->resv_[r].firm_e};
    for (int i = 0; i < n && k < ARMED_N; i++) {
      if (!used(i))
        continue;
      const NodeSched &s = nodes[i];
      if (!predicting(s))
        continue;
      const int64_t h = pred_half(s);
      // the current window when not decided yet (a granted one is a reservation above, a cut one stays cut), and
      // the following ones inside the horizon
      for (int64_t t = s.next_us + (s.win != WIN_NONE ? s.period_us : 0);
           t - h <= now + ARM_HORIZON_US && k < ARMED_N && s.period_us > 0; t += s.period_us)
        if (t + h > now)
          this->armed_[k++] = ArmedWin{t - h, t + h, false, false, t + HEARD_TAIL_US};
    }
    this->n_armed_ = k;
  }

  static bool better_(const NodeSched &a, const NodeSched &b) {
    if (a.cut_streak != b.cut_streak)
      return a.cut_streak > b.cut_streak;
    return a.next_us - pred_half(a) < b.next_us - pred_half(b);
  }

  /// Start of the last realised 120 ms stretch that can serve as a tap listen window.
  void note_qual_(int64_t now) {
    if (this->high_ && now - this->run_s_ >= QUAL_MIN_US) {
      const int64_t q = now - TAP_LEN_US > this->run_s_ ? now - TAP_LEN_US : this->run_s_;
      if (q > this->qual_start_) {
        this->qual_start_ = q;
        this->gen_++;
      }
    }
  }

  void end_run_(int64_t now) {
    this->push_past_(this->run_s_, now);
    this->note_qual_(now);
  }

  void push_ring_(Iv *ring, int &n, int64_t s, int64_t e) {
    if (n == PAST_N) {
      // full (should not happen: > 40 runs in 2 s): merge the two oldest, over-counting is the safe side
      ring[0].e = ring[1].e > ring[0].e ? ring[1].e : ring[0].e;
      for (int i = 1; i + 1 < n; i++)
        ring[i] = ring[i + 1];
      n--;
    }
    ring[n++] = Iv{s, e};
    this->gen_++;
  }
  void push_past_(int64_t s, int64_t e) { this->push_ring_(this->past_, this->np_, s, e); }

  static int64_t ring_load_(const Iv *ring, int nr, bool on, int64_t run_s, int64_t until, int64_t a, int64_t b) {
    Iv v[PAST_N + 1];
    int n = 0;
    for (int i = 0; i < nr; i++)
      v[n++] = ring[i];
    if (on)
      v[n++] = Iv{run_s, until};
    n = merge_ivs(v, n);
    return covered(v, n, a, b);
  }

  /// Realised budgeted HIGH time in (a, b]: finished budgeted runs + reply TX + the budgeted run in progress.
  int64_t load_(int64_t a, int64_t b) const {
    return ring_load_(this->bpast_, this->nbp_, this->bhigh_, this->brun_s_, this->last_tick_, a, b);
  }
  /// Realised HIGH time incl. tap listen windows in (a, b].
  int64_t total_load_(int64_t a, int64_t b) const {
    return ring_load_(this->past_, this->np_, this->high_, this->run_s_, this->last_tick_, a, b);
  }

  void expire_(int64_t now, int64_t eh) {
    int k = 0;
    for (int i = 0; i < this->np_; i++)
      if (this->past_[i].e > now - 2 * BUDGET_SPAN_US)
        this->past_[k++] = this->past_[i];
    this->np_ = k;
    k = 0;
    for (int i = 0; i < this->nbp_; i++)
      if (this->bpast_[i].e > now - 2 * BUDGET_SPAN_US)
        this->bpast_[k++] = this->bpast_[i];
    this->nbp_ = k;
    for (int r = 0; r < this->nr_;) {
      if (this->resv_[r].e - eh <= now)
        this->resv_[r] = this->resv_[--this->nr_];
      else
        r++;
    }
  }

  void add_resv_(int64_t s, int64_t e, int64_t firm_e, int16_t node, uint8_t kind) {
    if (this->nr_ < RESV_N)
      this->resv_[this->nr_++] = Resv{s, e, firm_e, node, kind};
    this->gen_++;
  }

  /// Planned runs (merged): realised past + the run in progress + reservations (skip[r] left out) + extra.
  /// Predictions count up to firm_e without taps (the rest of such a window is best effort under the guard).
  int plan_runs_(int64_t now, Iv *v, const bool *skip, const Iv *extra, int n_extra) const {
    int n = 0;
    for (int i = 0; i < this->np_; i++)
      if (this->past_[i].e > now - 2 * BUDGET_SPAN_US)
        v[n++] = this->past_[i];
    if (this->high_)
      v[n++] = Iv{this->run_s_, now};
    for (int r = 0; r < this->nr_; r++) {
      if (skip != nullptr && skip[r])
        continue;
      const Resv &x = this->resv_[r];
      v[n++] = Iv{x.s, (x.kind == RES_PRED && !this->tap_wanted_) ? x.firm_e : x.e};
    }
    for (int i = 0; i < n_extra; i++)
      v[n++] = extra[i];
    return merge_ivs(v, n);
  }

  /// Planned budgeted runs (merged): realised budgeted past + the budgeted run in progress + prediction
  /// reservations up to firm_e (skip[r] left out) + extra. Tap listen windows are not counted (decision 2026-12-25).
  int budget_runs_(int64_t now, Iv *v, const bool *skip, const Iv *extra, int n_extra) const {
    int n = 0;
    for (int i = 0; i < this->nbp_; i++)
      if (this->bpast_[i].e > now - 2 * BUDGET_SPAN_US)
        v[n++] = this->bpast_[i];
    if (this->bhigh_)
      v[n++] = Iv{this->brun_s_, now};
    for (int r = 0; r < this->nr_; r++) {
      if ((skip != nullptr && skip[r]) || this->resv_[r].kind != RES_PRED)
        continue;
      v[n++] = Iv{this->resv_[r].s, this->resv_[r].firm_e};
    }
    for (int i = 0; i < n_extra; i++)
      v[n++] = extra[i];
    return merge_ivs(v, n);
  }

  /// Planned timeline (merged runs + the tap listen windows planned around them) up to `horizon`.
  int timeline_(int64_t now, Iv *v, int cap, const bool *skip, const Iv *extra, int n_extra, int64_t horizon) const {
    int n = this->plan_runs_(now, v, skip, extra, n_extra);
    if (this->tap_wanted_) {
      n += tap_chain(v, n, this->qual_start_, now, horizon, v + n, cap - n, TAP_SLACK_US, this->peak_);
      n = merge_ivs(v, n);
    }
    return n;
  }

  /// Does every sliding second from now on stay within `cap` with the extra (candidate) windows? v0/n0 = timeline
  /// without them, v1/n1 = with them. A second that is over the cap without them (transfer, loop-tick quantisation)
  /// only fails if they add to it.
  static bool within_(const Iv *v0, int n0, const Iv *v1, int n1, int64_t now, int64_t horizon, int64_t cap) {
    auto check = [&](int64_t t) {
      if (t < now || t > horizon)
        return true;
      const int64_t l1 = covered(v1, n1, t - BUDGET_SPAN_US, t);
      return l1 <= cap || l1 <= covered(v0, n0, t - BUDGET_SPAN_US, t);
    };
    if (!check(now) || !check(horizon))
      return false;
    for (int i = 0; i < n1; i++)
      if (!check(v1[i].e) || !check(v1[i].s + BUDGET_SPAN_US))
        return false;
    for (int i = 0; i < n0; i++)
      if (!check(v0[i].e) || !check(v0[i].s + BUDGET_SPAN_US))
        return false;
    return true;
  }

  /// Does adding the extra (candidate) windows keep every sliding second from now on within PLAN_BUDGET_US (budgeted
  /// part: bextra, tap listen windows not counted) and, while taps listen, all HIGH within PLAN_TOTAL_US (textra,
  /// the tap listen windows re-planned with the candidate)? skip[r] = reservation r left out (nullptr = none).
  bool fits_(int64_t now, const Iv *bextra, const Iv *textra, int n_extra, const bool *skip) const {
    static constexpr int MAXV = FIT_N;
    int64_t last = now;
    for (int r = 0; r < this->nr_; r++)
      last = this->resv_[r].e > last ? this->resv_[r].e : last;
    for (int i = 0; i < n_extra; i++)
      last = textra[i].e > last ? textra[i].e : last;
    const int64_t horizon = last + BUDGET_SPAN_US;
    Iv *v0 = this->fit0_, *v1 = this->fit1_;  // scratch in the object (loop-task stack)
    int n0 = this->budget_runs_(now, v0, skip, nullptr, 0);
    int n1 = this->budget_runs_(now, v1, skip, bextra, n_extra);
    if (!within_(v0, n0, v1, n1, now, horizon, this->plan_b_))
      return false;
    if (!this->tap_wanted_)
      return true;  // without tap listen windows all HIGH is budgeted
    n0 = this->timeline_(now, v0, MAXV, skip, nullptr, 0, horizon);
    n1 = this->timeline_(now, v1, MAXV, skip, textra, n_extra, horizon);
    return within_(v0, n0, v1, n1, now, horizon, this->plan_t_);
  }

  /// Candidate interval for the total timeline (full window with taps: it serves as a tap listen window).
  Iv plan_iv_(const NodeSched &s, int64_t half) const {
    const int64_t fe = s.next_us + HEARD_TAIL_US;
    return Iv{s.next_us - half, this->tap_wanted_ ? s.next_us + half : fe};
  }
  /// Candidate interval for the budget: up to the predicted check-in + tail (the rest is best effort under the guard;
  /// with taps it serves as a tap listen window once the check-in was heard).
  static Iv budget_iv_(const NodeSched &s, int64_t half) { return Iv{s.next_us - half, s.next_us + HEARD_TAIL_US}; }

  void admit_(int64_t now, NodeSched *nodes, int idx) {
    NodeSched &s = nodes[idx];
    // the node's width (adaptive, widened after misses), else the adaptive base, else the narrowest
    const int64_t widths[3] = {pred_half(s), this->half_, PRED_HALF_US};
    for (int w = 0; w < 3; w++) {
      if (w > 0 && widths[w] >= widths[w - 1])
        continue;
      const Iv c = this->plan_iv_(s, widths[w]);
      const Iv cb = budget_iv_(s, widths[w]);
      if (this->fits_(now, &cb, &c, 1, nullptr)) {
        this->add_resv_(s.next_us - widths[w], s.next_us + widths[w], s.next_us + HEARD_TAIL_US, (int16_t) idx,
                        RES_PRED);
        s.win = WIN_GRANTED;
        this->stats_.granted++;
        return;
      }
    }
    const int64_t h = this->tick_est_ / 2;
    // adaptive width: windows wider than +-60 ms that have not started yet and lie within 1 s of this one shrink to
    // +-60 ms (group 9 behaviour) before anybody is cut - a wide window is a bonus only while nobody needs the room
    {
      const Iv cn = this->plan_iv_(s, PRED_HALF_US);
      Iv *saved = this->shrink_;  // original s/e of the shrunk reservations (scratch in the object)
      bool sh[RESV_N] = {};
      int nsh = 0;
      for (int r = 0; r < this->nr_; r++) {
        Resv &x = this->resv_[r];
        if (x.kind != RES_PRED || x.s - h <= now || x.e - x.s <= 2 * PRED_HALF_US + MS)
          continue;
        if (x.e < cn.s - BUDGET_SPAN_US || x.s > cn.e + BUDGET_SPAN_US)
          continue;
        saved[r] = Iv{x.s, x.e};
        sh[r] = true;
        nsh++;
        const int64_t c = x.firm_e - HEARD_TAIL_US;  // predicted check-in
        x.s = c - PRED_HALF_US;
        x.e = c + PRED_HALF_US;
      }
      if (nsh > 0) {
        const Iv cb = budget_iv_(s, PRED_HALF_US);
        if (this->fits_(now, &cb, &cn, 1, nullptr)) {
          this->gen_++;
          this->stats_.shrunk += nsh;
          this->add_resv_(s.next_us - PRED_HALF_US, s.next_us + PRED_HALF_US, s.next_us + HEARD_TAIL_US, (int16_t) idx,
                          RES_PRED);
          s.win = WIN_GRANTED;
          this->stats_.granted++;
          return;
        }
        for (int r = 0; r < this->nr_; r++)
          if (sh[r]) {
            this->resv_[r].s = saved[r].s;
            this->resv_[r].e = saved[r].e;
          }
      }
    }
    // preempt not yet started windows of nodes with a shorter cut streak (they would otherwise always win)
    bool skip[RESV_N] = {};
    int ns = 0;
    for (int r = 0; r < this->nr_; r++) {
      const Resv &x = this->resv_[r];
      if (x.kind == RES_PRED && x.s - h > now && x.node >= 0 && nodes[x.node].cut_streak < s.cut_streak) {
        skip[r] = true;
        ns++;
      }
    }
    const Iv c = this->plan_iv_(s, PRED_HALF_US);
    const Iv cb = budget_iv_(s, PRED_HALF_US);
    if (ns > 0 && this->fits_(now, &cb, &c, 1, skip)) {
      // give the preempted ones back where they still fit
      for (int r = 0; r < this->nr_; r++) {
        if (!skip[r])
          continue;
        const Resv &x = this->resv_[r];
        const Iv cc[2] = {c, Iv{x.s, this->tap_wanted_ ? x.e : x.firm_e}};
        const Iv ccb[2] = {cb, Iv{x.s, x.firm_e}};
        if (this->fits_(now, ccb, cc, 2, skip))
          skip[r] = false;
      }
      for (int r = 0; r < this->nr_;) {
        if (skip[r]) {
          const int16_t nd = this->resv_[r].node;
          nodes[nd].win = WIN_CUT;
          this->stats_.cut++;
          skip[r] = skip[this->nr_ - 1];
          this->resv_[r] = this->resv_[--this->nr_];
          this->gen_++;
        } else {
          r++;
        }
      }
      this->add_resv_(s.next_us - PRED_HALF_US, s.next_us + PRED_HALF_US, s.next_us + HEARD_TAIL_US, (int16_t) idx,
                      RES_PRED);
      s.win = WIN_GRANTED;
      this->stats_.granted++;
      return;
    }
    s.win = WIN_CUT;
    this->stats_.cut++;
  }

  Iv past_[PAST_N]{};  // realised HIGH runs (all) + reply TX, last 2 s
  int np_{0};
  Iv bpast_[PAST_N]{};  // realised budgeted HIGH runs (outside tap listen windows) + reply TX, last 2 s
  int nbp_{0};
  int64_t brun_s_{0};
  bool bhigh_{false};
  Resv resv_[RESV_N]{};
  int nr_{0};
  int64_t ticks_[8]{};
  int64_t fticks_[8]{};
  uint32_t tick_i_{0};
  uint32_t ftick_i_{0};
  int64_t tick_est_{TICK_DEFAULT_US};
  int64_t fast_est_{FAST_TICK_US};
  int64_t last_tick_{0};
  int64_t run_s_{0};
  int64_t qual_start_{-(1LL << 40)};
  bool high_{false};
  bool fast_{false};
  bool reply_room_{true};
  int64_t tap_due_{0};
  uint32_t gen_{0};        // bumped whenever runs / reservations change (tap plan cache)
  uint32_t chain_gen_{0};
  int64_t chain_at_{-1};   // cached start of the next planned tap listen window (INT64_MAX = none)
  bool tap_wanted_{false};
  bool adaptive_{true};
  bool arm_{false};
  int64_t half_{PRED_HALF_US};
  int64_t plan_b_{PLAN_BUDGET_US};
  int64_t cap_b_{BUDGET_US};
  int64_t plan_t_{PLAN_TOTAL_US};
  int64_t cap_t_{TOTAL_US};
  ArmedWin armed_[ARMED_N]{};
  int n_armed_{0};
  Stats stats_{};
  // scratch (contents meaningless between calls): kept here instead of on the loop-task stack (see file header)
  static constexpr int FIT_N = PAST_N + RESV_N + 4 + 24;
  mutable Iv fit0_[FIT_N];
  mutable Iv fit1_[FIT_N];
  mutable Iv peak_[PEAK_SCRATCH_N];
  Iv shrink_[RESV_N];
};

// ---- stall guard (group 10): window edges while the ESPHome loop is blocked ------------------------------------
// The listening level is normally switched by the loop. Another component can block the loop for seconds
// (production 2026-12-25: the dashboard package downloads with a synchronous HTTP request, 4-5 s, every 15 min in a
// fixed phase -> one lost check-in per download). A 5 ms timer calls step(): while the loop has been silent for
// STALL_US it realises the windows the loop armed (planned runs in full; provisional prediction windows against its
// own record of the realised HIGH time, cap = the planner's budget cap) and the tap listen windows (120 ms every
// 800 ms), else it does nothing. The loop hands the realised runs to the planner when it is back (take_runs()).
static constexpr int64_t STALL_US = 50 * MS;
static constexpr int64_t STALL_STEP_US = 5 * MS;

class StallGuard {
 public:
  static constexpr int RUNS_N = 16;
  using Win = Planner::ArmedWin;

  /// Loop side, every tick (under the lock shared with step()).
  /// pre_b / pre_t = the planner's realised budgeted / all HIGH time in the last second (Planner::load(),
  /// total_load()), cap / cap_t = its caps.
  void arm(int64_t now, const Win *w, int n, bool tap, int64_t tap_last, int64_t cap, int64_t cap_t, int64_t pre_b,
           int64_t pre_t, bool enabled) {
    this->loop_us_ = now;
    this->pre_b_ = pre_b;
    this->pre_t_ = pre_t;
    this->cap_t_ = cap_t;
    this->n_ = n < Planner::ARMED_N ? n : Planner::ARMED_N;
    for (int i = 0; i < this->n_; i++) {
      this->w_[i] = w[i];
      this->ok_[i] = w[i].firm;
    }
    this->tap_ = tap;
    if (tap_last > this->tap_last_)
      this->tap_last_ = tap_last;
    this->cap_ = cap;
    this->enabled_ = enabled;
  }
  /// Loop side, first thing in a loop iteration: the loop is back - close a run the guard still has open (the
  /// planner must know it before it plans; the level is the loop's again from this tick on).
  void resume(int64_t now) {
    this->loop_us_ = now;
    if (this->on_)
      this->close_(now);
    this->stalled_ = false;
  }
  /// Loop side: runs realised since the last call (closed ones; budget[i] = counts against the budget). Returns
  /// the count written to out.
  int take_runs(Iv *out, bool *budget, int cap) {
    const int k = this->nr_ < cap ? this->nr_ : cap;
    for (int i = 0; i < k; i++) {
      out[i] = this->runs_[i];
      budget[i] = this->runb_[i];
    }
    this->nr_ = 0;
    return k;
  }
  /// Timer side. Returns -1 = loop alive / disabled (no action), 1 = HIGH, 0 = back to the idle level.
  int step(int64_t now) {
    if (!this->enabled_ || now - this->loop_us_ < STALL_US) {
      if (this->on_)
        this->close_(now);
      this->stalled_ = false;
      return -1;
    }
    this->stalled_ = true;
    bool want = false, bwant = false;
    // what the loop realised before the stall and may still be inside the sliding second (upper bound)
    const int64_t left = BUDGET_SPAN_US - (now - this->loop_us_);
    const int64_t pb = left <= 0 ? 0 : (this->pre_b_ < left ? this->pre_b_ : left);
    const int64_t pt = left <= 0 ? 0 : (this->pre_t_ < left ? this->pre_t_ : left);
    const int64_t lb = this->load_(now - BUDGET_SPAN_US, now, false) + pb;
    const int64_t lt = this->load_(now - BUDGET_SPAN_US, now, true) + pt;
    for (int i = 0; i < this->n_ && !bwant; i++) {
      const Win &x = this->w_[i];
      if (x.s > now || now >= x.e)
        continue;
      if (!this->ok_[i]) {
        // provisional prediction window: admitted once, if its planned part (up to the predicted check-in + tail)
        // fits the caps together with the planned runs still to come within one second
        int64_t firm = 0, firm_t = 0;
        for (int j = 0; j < this->n_; j++) {
          const Win &y = this->w_[j];
          if (j == i || !this->ok_[j] || y.e <= now || y.s >= now + BUDGET_SPAN_US)
            continue;
          const int64_t ye = y.fe < now + BUDGET_SPAN_US ? y.fe : now + BUDGET_SPAN_US;
          const int64_t d = ye - (y.s > now ? y.s : now);
          if (d <= 0)
            continue;
          firm_t += d;
          firm += y.tap ? 0 : d;
        }
        const int64_t len = x.fe > now ? x.fe - now : 0;
        this->ok_[i] = lb + len + firm <= this->cap_ &&
                       (!this->tap_ || lt + len + firm_t + TAP_LEN_US <= this->cap_t_);
        if (!this->ok_[i]) {
          this->w_[i].e = now;  // refused: never re-checked
          continue;
        }
      }
      // beyond the planned part (late check-in side): only while the realised second has room (like the planner's
      // hard guard; the guard cannot see the check-in that would end the window)
      if (now >= x.fe && !x.tap) {
        int64_t ahead = 0, ahead_t = 0;  // planned parts of the admitted windows still to come within one second
        for (int j = 0; j < this->n_; j++) {
          const Win &y = this->w_[j];
          if (j == i || !this->ok_[j] || y.fe <= now || y.s >= now + BUDGET_SPAN_US)
            continue;
          const int64_t d = (y.fe < now + BUDGET_SPAN_US ? y.fe : now + BUDGET_SPAN_US) - (y.s > now ? y.s : now);
          ahead_t += d;
          ahead += y.tap ? 0 : d;
        }
        if (lb + ahead + STALL_STEP_US > this->cap_ || (this->tap_ && lt + ahead_t + STALL_STEP_US > this->cap_t_))
          continue;
      }
      want = true;
      bwant = bwant || !x.tap;
    }
    if (this->tap_) {
      if (this->on_ && now - this->run_s_ >= QUAL_MIN_US && now - TAP_LEN_US > this->tap_last_)
        this->tap_last_ = now - TAP_LEN_US > this->run_s_ ? now - TAP_LEN_US : this->run_s_;  // serves as one
      if (!want && now < this->tap_until_)
        want = true;
      if (!want && now - this->tap_last_ >= TAP_LEN_US + TAP_GAP_US) {
        // due: start once it fits the total cap of the realised second, at most TAP_POSTPONE_US late; a planned
        // window starting within that time serves instead
        bool soon = false;
        for (int j = 0; j < this->n_ && !soon; j++)
          soon = this->ok_[j] && this->w_[j].e - this->w_[j].s >= TAP_LEN_US && this->w_[j].s > now &&
                 this->w_[j].s <= this->tap_last_ + TAP_LEN_US + TAP_GAP_US + TAP_POSTPONE_US;
        const bool late = now - this->tap_last_ >= TAP_LEN_US + TAP_GAP_US + TAP_POSTPONE_US;
        if (late || (!soon && lt + TAP_LEN_US <= this->cap_t_)) {
          this->tap_last_ = now;
          this->tap_until_ = now + TAP_LEN_US;
          want = true;
        }
      }
    }
    if (this->on_ && (!want || bwant != this->bon_))
      this->close_(now);
    if (want && !this->on_) {
      this->on_ = true;
      this->bon_ = bwant;
      this->run_s_ = now;
    }
    return want ? 1 : 0;
  }
  bool stalled() const { return this->stalled_; }
  bool on() const { return this->on_; }
  /// The guard's run in progress counts against the budget (not a tap listen window).
  bool budgeted() const { return this->on_ && this->bon_; }

 protected:
  void close_(int64_t now) {
    this->on_ = false;
    if (this->nr_ < RUNS_N) {
      this->runb_[this->nr_] = this->bon_;
      this->runs_[this->nr_++] = Iv{this->run_s_, now};
    } else {
      this->runs_[RUNS_N - 1].e = now;  // full (loop away for long): merge into the last, over-counting is safe
      this->runb_[RUNS_N - 1] = true;
    }
    this->hist_[this->nh_ % HIST_N] = Iv{this->run_s_, now};
    this->histb_[this->nh_++ % HIST_N] = this->bon_;
    if (now - this->run_s_ >= QUAL_MIN_US) {
      const int64_t q = now - TAP_LEN_US > this->run_s_ ? now - TAP_LEN_US : this->run_s_;
      if (q > this->tap_last_)
        this->tap_last_ = q;
    }
  }
  /// Realised guard HIGH in (a, b]: all = true incl. its tap listen windows, else the budgeted runs only.
  int64_t load_(int64_t a, int64_t b, bool all) const {
    int64_t sum = 0;
    for (int i = 0; i < HIST_N; i++) {
      if (!all && !this->histb_[i])
        continue;
      const Iv &v = this->hist_[i];
      const int64_t s = v.s > a ? v.s : a, e = v.e < b ? v.e : b;
      if (e > s)
        sum += e - s;
    }
    if (this->on_ && (all || this->bon_)) {
      const int64_t s = this->run_s_ > a ? this->run_s_ : a;
      if (b > s)
        sum += b - s;
    }
    return sum;
  }
  static constexpr int HIST_N = 8;
  Win w_[Planner::ARMED_N]{};
  bool ok_[Planner::ARMED_N]{};
  int n_{0};
  Iv runs_[RUNS_N]{};
  bool runb_[RUNS_N]{};
  int nr_{0};
  Iv hist_[HIST_N]{};
  bool histb_[HIST_N]{};
  int64_t pre_b_{0};
  int64_t pre_t_{0};
  int64_t cap_t_{TOTAL_US};
  uint32_t nh_{0};
  int64_t loop_us_{0};
  int64_t run_s_{0};
  int64_t tap_last_{-(1LL << 40)};
  int64_t tap_until_{0};
  int64_t cap_{BUDGET_US};
  bool tap_{false};
  bool on_{false};
  bool bon_{false};  // the run in progress counts against the budget (not a tap listen window)
  bool enabled_{false};
  bool stalled_{false};
};

// ---- check-in predictions across a software restart (design decision 8) -------------------------------------
// on_shutdown() writes the predictions into RTC_NOINIT memory (kept over a software reset, garbage after a power
// loss); setup() restores them when magic, CRC and the RTC clock (continuous over a software reset) agree, so the
// first periodic check-in after an OTA / restart falls into a prediction window instead of waiting for the hunt.
static constexpr uint32_t SNAP_MAGIC = 0x31504E53u;          // "SNP1"
static constexpr uint64_t SNAP_MAX_AGE_US = 600ULL * 1000000ULL;  // restart must finish within 10 min

struct SnapHeader {
  uint32_t magic;
  uint32_t crc;      // over count, rtc_us and the entries
  uint64_t rtc_us;   // RTC time at the snapshot
  uint16_t count;    // entries written (= radio table size)
  uint16_t reserved;
  uint32_t reserved2;
};
struct SnapEntry {   // 16 B per table entry (index = radio table index)
  uint32_t eui_hash;   // 0 = no prediction
  uint32_t next_ms;    // next predicted check-in, ms after the snapshot
  uint32_t period_ms;
  uint16_t last_interval;
  uint16_t last_seq;
};
static_assert(sizeof(SnapEntry) == 16, "SnapEntry must stay 16 B");

inline uint32_t eui_hash(const uint8_t *eui) {
  uint32_t h = 0x811C9DC5u;  // FNV-1a
  for (int i = 0; i < 8; i++)
    h = (h ^ eui[i]) * 0x01000193u;
  return h ? h : 1;
}

inline uint32_t snap_crc(const SnapHeader &h, const SnapEntry *e) {
  uint32_t c = 0xFFFFFFFFu;
  auto feed = [&c](const void *p, size_t n) {
    const uint8_t *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) {
      c ^= b[i];
      for (int k = 0; k < 8; k++)
        c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
  };
  feed(&h.rtc_us, sizeof(h.rtc_us));
  feed(&h.count, sizeof(h.count));
  feed(e, sizeof(SnapEntry) * h.count);
  return ~c;
}

/// Write the predictions of n entries. euis[i] = EUI of entry i (nullptr = free entry).
inline void snap_save(SnapHeader *h, SnapEntry *e, int n, const NodeSched *s, const uint8_t *const *euis,
                      int64_t now_us, uint64_t rtc_us) {
  for (int i = 0; i < n; i++) {
    SnapEntry &x = e[i];
    x = SnapEntry{};
    if (euis[i] == nullptr || s[i].last_us == 0 || s[i].period_us <= 0)
      continue;
    int64_t next = s[i].next_us;
    while (next < now_us)
      next += s[i].period_us;
    x.eui_hash = eui_hash(euis[i]);
    x.next_ms = (uint32_t) ((next - now_us) / 1000);
    x.period_ms = (uint32_t) (s[i].period_us / 1000);
    x.last_interval = s[i].last_interval;
    x.last_seq = s[i].last_seq;
  }
  h->rtc_us = rtc_us;
  h->count = (uint16_t) n;
  h->reserved = 0;
  h->reserved2 = 0;
  h->crc = snap_crc(*h, e);
  h->magic = SNAP_MAGIC;
}

/// Restore into s[0..n) (entries already assigned, euis as for snap_save). Returns the number of restored
/// predictions, -1 when the snapshot is invalid (power loss, CRC, RTC jump, too old). Clears the snapshot.
inline int snap_restore(SnapHeader *h, const SnapEntry *e, int cap, int n, NodeSched *s, const uint8_t *const *euis,
                        int64_t now_us, uint64_t rtc_now) {
  const bool valid = h->magic == SNAP_MAGIC && h->count <= cap && snap_crc(*h, e) == h->crc &&
                     rtc_now >= h->rtc_us && rtc_now - h->rtc_us < SNAP_MAX_AGE_US;
  if (!valid) {
    h->magic = 0;
    return -1;
  }
  const int64_t elapsed = (int64_t) (rtc_now - h->rtc_us);
  int restored = 0;
  for (int i = 0; i < n && i < h->count; i++) {
    const SnapEntry &x = e[i];
    if (euis[i] == nullptr || x.eui_hash == 0 || x.eui_hash != eui_hash(euis[i]) || x.period_ms == 0)
      continue;
    NodeSched &t = s[i];
    t.period_us = (int64_t) x.period_ms * 1000;
    int64_t next = now_us + (int64_t) x.next_ms * 1000 - elapsed;
    while (next < now_us - PRED_HALF_US)
      next += t.period_us;
    t.next_us = next;
    t.last_us = next - t.period_us;
    if (t.last_us == 0)
      t.last_us = -1;  // 0 means "never heard"
    t.anchor_us = t.last_us;
    t.locked = true;  // period measured before the restart
    t.gmiss = 0;
    t.cut_streak = 0;
    t.win = WIN_NONE;
    t.last_interval = x.last_interval;
    t.last_seq = x.last_seq;
    t.misses = 0;
    restored++;
  }
  h->magic = 0;  // one restore per snapshot
  return restored;
}

}  // namespace bwry22_sched
