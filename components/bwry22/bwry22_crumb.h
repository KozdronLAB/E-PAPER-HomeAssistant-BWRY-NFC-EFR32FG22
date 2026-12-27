// SPDX-License-Identifier: GPL-3.0-or-later
// Crash breadcrumb of the BWRY 2.2 HA controller (incident 2026-12-26, controller-bridge-mode group 10 note).
// A few words in RTC memory that survive a panic / watchdog reset (not a power loss): where the controller's loop
// was, whether the stall-guard timer callback or the reply task were running, the uptime and the smallest free
// stack of the ESPHome loop task. setup() turns the previous run's breadcrumb + the reset reason into one line
// (log + optional "Last reset" text sensor) - no serial console needed to tell a stack overflow / watchdog / panic
// in the radio core from a normal restart.
// Pure logic (no ESP-IDF): tested on the host (tests/bwry22_crumb_host.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace bwry22_crumb {

static constexpr uint32_t MAGIC = 0x4B5A4C43;  // "KZLC"

enum Stage : uint8_t {
  ST_NONE = 0,
  ST_SETUP = 1,
  ST_EVENTS = 2,    // loop(): radio events from the ISR queue
  ST_SCHED = 3,     // loop(): listening scheduler (Planner)
  ST_OTHER = 4,     // loop(): slots / entities / stats
  ST_OUTSIDE = 5,   // left loop(): another component or ESPHome itself
  ST_SHUTDOWN = 6,  // on_shutdown(): restart / OTA in progress
};

inline const char *stage_name(uint8_t s) {
  switch (s) {
    case ST_SETUP:
      return "setup";
    case ST_EVENTS:
      return "radio events";
    case ST_SCHED:
      return "scheduler";
    case ST_OTHER:
      return "slots/entities";
    case ST_OUTSIDE:
      return "outside bwry22";
    case ST_SHUTDOWN:
      return "shutdown";
    default:
      return "?";
  }
}

struct Crumb {
  uint32_t magic;
  uint32_t boots;           // resets since the last power-on
  uint32_t check;           // magic ^ boots ^ 0xA5A5A5A5 (garbage after a power loss fails it)
  uint32_t uptime_s;        // written by the loop once per second
  uint32_t loop_stack_min;  // smallest free loop-task stack seen (bytes), 0 = not measured yet
  volatile uint8_t stage;     // Stage of the controller's loop
  volatile uint8_t in_timer;  // 1 while the stall-guard timer callback runs
  volatile uint8_t in_reply;  // 1 while the reply task transmits
  uint8_t reserved;
};

inline uint32_t check_of(const Crumb &c) { return c.magic ^ c.boots ^ 0xA5A5A5A5u; }
inline bool valid(const Crumb &c) { return c.magic == MAGIC && c.check == check_of(c); }

/// Start of a run: returns a copy of the previous run (valid() tells whether it is usable) and resets c for this run.
inline Crumb begin(Crumb &c) {
  const Crumb prev = c;
  const bool ok = valid(prev);
  c.magic = MAGIC;
  c.boots = ok ? prev.boots + 1 : 0;
  c.check = check_of(c);
  c.uptime_s = 0;
  c.loop_stack_min = 0;
  c.stage = ST_SETUP;
  c.in_timer = 0;
  c.in_reply = 0;
  c.reserved = 0;
  return prev;
}

/// Lower the recorded minimum free loop stack.
inline void note_stack(Crumb &c, uint32_t free_bytes) {
  if (c.loop_stack_min == 0 || free_bytes < c.loop_stack_min)
    c.loop_stack_min = free_bytes;
}

/// One line about the previous run. reason = reset reason text (esp_reset_reason()).
inline int format(char *buf, size_t n, const char *reason, const Crumb &prev) {
  if (!valid(prev))
    return std::snprintf(buf, n, "%s (no breadcrumb: power-on or RTC memory lost)", reason);
  char st[40] = "";
  if (prev.loop_stack_min != 0)
    std::snprintf(st, sizeof(st), ", loop stack min free %u B", (unsigned) prev.loop_stack_min);
  return std::snprintf(buf, n, "%s after %u s; bwry22 loop: %s%s%s%s; boot %u", reason, (unsigned) prev.uptime_s,
                       stage_name(prev.stage), prev.in_timer ? "; IN stall-guard timer" : "",
                       prev.in_reply ? "; IN reply TX" : "", st, (unsigned) prev.boots + 1);
}

}  // namespace bwry22_crumb
