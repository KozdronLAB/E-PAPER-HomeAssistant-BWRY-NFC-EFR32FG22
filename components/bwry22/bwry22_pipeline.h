// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Image pipeline of the BWRY 2.2 HA controller (change ha-image-pipeline, YAML option content_sources:, slot mode):
// per-slot entities (Content source, Dashboard URL, Dashboard interval, Refresh from/to hour, Skip unchanged, Render
// dashboard, Dashboard status), the download task (ESP-IDF esp_http_client in its own FreeRTOS task, PNG decoded
// chunk by chunk straight into a pool frame, bwry22_png.h) and the hand-over of finished frames to the slots.
// The ESPHome loop never waits for the network: it only queues jobs, takes results and calls submit_image().
// Scheduling / queue / pool decisions: bwry22_content.h (pure logic, host tests).
// Without content_sources: this header compiles to nothing (USE_BWRY22_CONTENT).
#pragma once

#include "esphome/core/defines.h"

#ifdef USE_BWRY22_CONTENT

#include "bwry22.h"
#include "bwry22_content.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace esphome {
namespace bwry22 {

class Bwry22Content;

enum ContentNumberKind : uint8_t { CN_INTERVAL = 0, CN_FROM_HOUR = 1, CN_TO_HOUR = 2, CN_COUNT };

/// "Content source" (Tekst / Dashboard / Grafika). Stored exactly like the template select of
/// pakiety/bwry22-dashboard.yaml (size_t index, entity preference key), so slot 1 keeps its value.
class ContentSelect : public select::Select {
 public:
  void set_content(Bwry22Content *c, int idx) {
    this->content_ = c;
    this->idx_ = idx;
  }
  void set_initial_index(uint8_t i) { this->initial_ = i; }
  uint8_t restore();

 protected:
  void control(size_t index) override;
  Bwry22Content *content_{nullptr};
  int idx_{0};
  uint8_t initial_{0};
  ESPPreferenceObject pref_;
};

/// "Dashboard URL" (max 255 B). Stored exactly like template::TextSaver<255> of the package (length-prefixed
/// uint8_t[256] under the TemplateText key incl. its min/max length + pattern term).
class ContentText : public text::Text {
 public:
  static constexpr size_t MAX = 255;
  void set_content(Bwry22Content *c, int idx) {
    this->content_ = c;
    this->idx_ = idx;
  }
  void restore(const char *initial);

 protected:
  void control(const std::string &value) override;
  Bwry22Content *content_{nullptr};
  int idx_{0};
  ESPPreferenceObject pref_;
};

/// "Dashboard interval" (min, 0 = on request only), "Refresh from hour", "Refresh to hour". float entity preference
/// like the package's template number.
class ContentNumber : public number::Number {
 public:
  void set_content(Bwry22Content *c, int idx, uint8_t kind) {
    this->content_ = c;
    this->idx_ = idx;
    this->kind_ = kind;
  }
  void set_initial_value(float v) { this->initial_ = v; }
  float restore();

 protected:
  void control(float value) override;
  Bwry22Content *content_{nullptr};
  int idx_{0};
  uint8_t kind_{CN_INTERVAL};
  float initial_{0};
  ESPPreferenceObject pref_;
};

/// "Skip unchanged" (restore_mode from YAML, default on).
class ContentSwitch : public switch_::Switch {
 public:
  void set_content(Bwry22Content *c, int idx) {
    this->content_ = c;
    this->idx_ = idx;
  }

 protected:
  void write_state(bool state) override;
  Bwry22Content *content_{nullptr};
  int idx_{0};
};

/// "Render dashboard": download the slot's image now (manual request, before periodic ones).
class ContentButton : public button::Button {
 public:
  void set_content(Bwry22Content *c, int idx) {
    this->content_ = c;
    this->idx_ = idx;
  }

 protected:
  void press_action() override;
  Bwry22Content *content_{nullptr};
  int idx_{0};
};

class Bwry22Content : public Component {
 public:
  static constexpr size_t URL_MAX = ContentText::MAX;
  static constexpr uint32_t TASK_STACK = 8192;      // esp_http_client + pngle callbacks (+ TLS for https)
  static constexpr UBaseType_t TASK_PRIO = 1;       // = the ESPHome loop task; kzl_reply is far above
  static constexpr size_t READ_CHUNK = 1024;        // bytes per esp_http_client_read() (task stack)
  static constexpr uint32_t MAX_BYTES = 512 * 1024; // PNG larger than this: "obraz za duży"

  void set_controller(Bwry22Controller *c) { this->controller_ = c; }
  void set_frame_buffers(int k) { this->pool_n_ = k; }
  void set_fetch_timeout(uint32_t ms) { this->timeout_ms_ = ms; }
  void set_initial_url(const char *u) { this->initial_url_ = u; }
  void set_node(int idx, Bwry22Node *n);
  void set_source_select(int idx, ContentSelect *s) { this->select_[idx] = s; }
  void set_url_text(int idx, ContentText *t) { this->url_[idx] = t; }
  void set_number(int idx, uint8_t kind, ContentNumber *n) { this->numbers_[idx][kind] = n; }
  void set_skip_switch(int idx, ContentSwitch *s) { this->skip_[idx] = s; }
  void set_status_text_sensor(int idx, text_sensor::TextSensor *s) { this->status_[idx] = s; }

  void setup() override;
  void loop() override;
  void dump_config() override;
  // before the slots (DATA): their first render already knows the source of every slot
  float get_setup_priority() const override { return setup_priority::DATA + 1.0f; }

  // ---- entities
  void on_source(int idx, uint8_t source, bool user);
  void on_url(int idx, const std::string &url, bool user);
  void on_number(int idx, uint8_t kind, float value);
  void on_skip(int idx, bool on);
  void on_render_pressed(int idx);
  /// Settings of slot idx for the slot export (bwry22_slot_export): contract source name (text / dashboard /
  /// picture), image address, refresh interval in minutes.
  const char *export_source(int idx) const;
  std::string export_url(int idx) const;
  uint16_t export_period(int idx) const;

  // ---- slots (Bwry22Node::render_now_): true = the pipeline handled the render of this slot (image source),
  // false = draw the built-in / lambda layout (source Tekst)
  bool render(Bwry22Node *node);

  // ---- download task
  struct Job {
    int8_t slot;
    int8_t buf;
    uint16_t gen;
    uint32_t timeout_ms;
    char url[URL_MAX + 1];
  };
  struct Done {
    int8_t slot;
    int8_t buf;
    uint16_t gen;     // Job::gen (a changed address / source while downloading discards the result)
    uint8_t result;   // bwry22_content::Result
    int http;         // HTTP status (0: none)
    int err;          // esp_err_t of open/read (0: none)
    uint32_t crc;
    uint32_t bytes;
    uint32_t width;
    uint32_t height;
    uint32_t ms;      // duration
    char detail[40];  // decoder message on R_ERR_DECODE
  };

 protected:
  static void task_entry_(void *arg);
  void fetch_(const Job &job, Done *d);
  void finish_(const Done &d);
  void start_next_(uint32_t now);
  void set_status_(int idx, const char *msg);
  int local_hour_();
  uint8_t *frame_(int buf) { return this->pool_ + (size_t) buf * bwry22_image::FRAME_BYTES; }
  void drop_frame_(int idx);
  void request_(int idx);
  void changed_(int idx);

  Bwry22Controller *controller_{nullptr};
  int pool_n_{2};
  uint32_t timeout_ms_{20000};
  const char *initial_url_{""};
  bwry22_content::Pipeline pipe_;
  uint8_t *pool_{nullptr};
  bool ready_{false};
  QueueHandle_t job_q_{nullptr};
  QueueHandle_t done_q_{nullptr};
  TaskHandle_t task_{nullptr};
  bool busy_{false};
  int busy_slot_{-1};
  uint32_t busy_start_ms_{0};
  uint32_t last_tick_ms_{0};
  Bwry22Node *nodes_[bwry22_content::MAX_SLOTS]{};
  ContentSelect *select_[bwry22_content::MAX_SLOTS]{};
  ContentText *url_[bwry22_content::MAX_SLOTS]{};
  ContentNumber *numbers_[bwry22_content::MAX_SLOTS][CN_COUNT]{};
  ContentSwitch *skip_[bwry22_content::MAX_SLOTS]{};
  text_sensor::TextSensor *status_[bwry22_content::MAX_SLOTS]{};
  std::string urls_[bwry22_content::MAX_SLOTS];
  uint16_t gen_[bwry22_content::MAX_SLOTS]{};
  uint32_t downloads_{0};
  uint32_t errors_{0};
};

}  // namespace bwry22
}  // namespace esphome

#endif  // USE_BWRY22_CONTENT
