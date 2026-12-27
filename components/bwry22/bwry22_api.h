// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Home Assistant events of the BWRY 2.2 HA controller over the native ESPHome API (bridge front and slot export).
// An event goes out only when EVERY connected, authenticated API client has room in its TX buffer: ESPHome ORs the
// per-client results, so with two clients an event could be lost silently at one of them (ha-bridge-spike).
// Public API used (ESPHome 2026.11.3 / 2026.12.1, docs/deweloper/kontrakt-mostu.md "Dostarczanie zdarzeń"):
// APIServer::active_clients(), APIConnection::try_to_clear_buffer(), is_authenticated(), is_marked_for_removal(),
// send_homeassistant_action(). The version-dependent part is deliver() below - the only place to change when ESPHome
// exposes a per-client delivery result (docs/deweloper/esphome-upstream-zdarzenia.md).
#pragma once

#include "esphome/core/defines.h"

#if defined(USE_API) && defined(USE_API_HOMEASSISTANT_SERVICES)
#include <string>

#include "esphome/components/api/api_server.h"
#include "esphome/core/macros.h"
#include "esphome/core/string_ref.h"
#include "esphome/core/version.h"

#include "bwry22_bridge_proto.h"

namespace esphome::bwry22 {

class ApiEventSink : public bwry22_bridge::EventSink {
 public:
  bwry22_bridge::SinkState ready() override {
    if (api::global_api_server == nullptr)
      return bwry22_bridge::SINK_NO_CLIENT;
    bool any = false;
    for (auto &c : api::global_api_server->active_clients()) {
      if (c->is_marked_for_removal() || !c->is_authenticated())
        continue;  // closing / still in the handshake: cannot receive events
      any = true;
      if (!c->try_to_clear_buffer(false))
        return bwry22_bridge::SINK_WAIT;
    }
    return any ? bwry22_bridge::SINK_READY : bwry22_bridge::SINK_NO_CLIENT;
  }

  bool send(const bwry22_bridge::Event &e) override {
    this->name_ = "esphome.bwry22_";
    this->name_ += bwry22_bridge::EV_NAMES[e.type];
    api::HomeassistantActionRequest req;
    req.service = ProgmemStringRef(StringRef(this->name_));
    req.is_event = true;
    req.data.init(e.kv.size());
    for (const auto &kv : e.kv) {
      auto &m = req.data.emplace_back();
      m.key = ProgmemStringRef(StringRef(kv.key));
      m.value = ProgmemStringRef(StringRef(kv.value));  // the event lives until the send returns
    }
    return deliver(req);
  }

  /// true = at least one subscribed client took the event.
  static bool deliver(const api::HomeassistantActionRequest &req) {
#if ESPHOME_VERSION_CODE >= VERSION_CODE(2026, 12, 0)
    // 2026.12: the server checks the subscription per client and returns the OR of the send results
    return api::global_api_server->send_homeassistant_action(req);
#else
    // 2026.11: APIConnection::send_homeassistant_action() checks the subscription itself and returns "subscribed";
    // APIServer's version returns nothing, so ask every client ourselves
    bool subscribed = false;
    for (auto &c : api::global_api_server->active_clients()) {
      if (c->is_marked_for_removal() || !c->is_authenticated())
        continue;
      subscribed |= c->send_homeassistant_action(req);
    }
    return subscribed;
#endif
  }

 protected:
  std::string name_;
};

}  // namespace esphome::bwry22

#endif
