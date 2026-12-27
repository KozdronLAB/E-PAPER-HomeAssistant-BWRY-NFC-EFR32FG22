// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KozdronLAB
//
// Image pipeline (change ha-image-pipeline, YAML content_sources:): entities, download task, hand-over to the slots.
// See bwry22_pipeline.h. Compiled to nothing without the option.
#include "bwry22_pipeline.h"

#ifdef USE_BWRY22_CONTENT

#include <cinttypes>
#include <cmath>
#include <cstring>

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/macros.h"
#include "esphome/core/version.h"
#ifdef USE_NETWORK
#include "esphome/components/network/util.h"
#endif

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include "bwry22_png.h"

namespace esphome {
namespace bwry22 {

static const char *const TAG = "bwry22.content";

using namespace bwry22_content;

// ================================================================ entities
uint8_t ContentSelect::restore() {
  size_t index = this->initial_;
  this->pref_ = this->make_entity_preference<size_t>();  // = template select (restore_value) of the package
  size_t saved;
  if (this->pref_.load(&saved) && saved < this->size())
    index = saved;
  this->publish_state(index);
  return (uint8_t) index;
}

void ContentSelect::control(size_t index) {
  this->publish_state(index);
  size_t v = index;
  this->pref_.save(&v);
  this->content_->on_source(this->idx_, (uint8_t) index, true);
}

void ContentText::restore(const char *initial) {
  std::string value = initial != nullptr ? initial : "";
  // key and layout of template::TemplateText + TextSaver<255> (package pakiety/bwry22-dashboard.yaml)
  const uint32_t extra = (this->traits.get_min_length() << 2) + (this->traits.get_max_length() << 4) +
                         (fnv1_hash(this->traits.get_pattern_c_str()) << 6);
  uint8_t tmp[MAX + 1];
#if ESPHOME_VERSION_CODE >= VERSION_CODE(2026, 12, 0)
  const uint32_t key = this->preference_key_base_() + extra;
  this->pref_ = global_preferences->make_preference<uint8_t[MAX + 1]>(key);
  const bool has = migrate_preference(this->pref_, tmp, MAX + 1, this->old_preference_key_base_() + extra, key);
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  const uint32_t key = this->get_preference_hash() + extra;
#pragma GCC diagnostic pop
  this->pref_ = global_preferences->make_preference<uint8_t[MAX + 1]>(key);
  const bool has = this->pref_.load(&tmp);
#endif
  if (has) {
    size_t len = tmp[0];
    if (len > MAX)
      len = MAX;
    value.assign(reinterpret_cast<const char *>(tmp + 1), len);
  }
  this->publish_state(value);
  this->content_->on_url(this->idx_, value, false);
}

void ContentText::control(const std::string &value) {
  const std::string v = value.substr(0, MAX);
  this->publish_state(v);
  uint8_t tmp[MAX + 1]{};
  tmp[0] = (uint8_t) v.size();
  memcpy(tmp + 1, v.data(), v.size());
  this->pref_.save(&tmp);
  this->content_->on_url(this->idx_, v, true);
}

float ContentNumber::restore() {
  float v;
  this->pref_ = this->make_entity_preference<float>();  // = template number (restore_value) of the package
  if (!this->pref_.load(&v) || std::isnan(v))
    v = this->initial_;
  v = clamp(v, this->traits.get_min_value(), this->traits.get_max_value());
  this->publish_state(v);
  this->content_->on_number(this->idx_, this->kind_, v);
  return v;
}

void ContentNumber::control(float value) {
  this->publish_state(value);
  this->pref_.save(&value);
  this->content_->on_number(this->idx_, this->kind_, value);
}

void ContentSwitch::write_state(bool state) {
  this->publish_state(state);
  this->content_->on_skip(this->idx_, state);
}

void ContentButton::press_action() { this->content_->on_render_pressed(this->idx_); }

// ================================================================ pipeline
void Bwry22Content::set_node(int idx, Bwry22Node *n) {
  if (idx >= 0 && idx < MAX_SLOTS)
    this->nodes_[idx] = n;
}

void Bwry22Content::setup() {
  int n = 0;
  for (int i = 0; i < MAX_SLOTS; i++)
    if (this->nodes_[i] != nullptr)
      n = i + 1;
  this->pipe_.configure(n, this->pool_n_);
  // pool allocated once (contiguous, no fragmentation from repeated downloads)
  this->pool_ = static_cast<uint8_t *>(heap_caps_malloc((size_t) this->pipe_.pool_size() * bwry22_image::FRAME_BYTES,
                                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  this->job_q_ = xQueueCreate(1, sizeof(Job));
  this->done_q_ = xQueueCreate(1, sizeof(Done));
  this->ready_ = this->pool_ != nullptr && this->job_q_ != nullptr && this->done_q_ != nullptr &&
                 xTaskCreate(&Bwry22Content::task_entry_, "bwry22_fetch", TASK_STACK, this, TASK_PRIO, &this->task_) ==
                     pdPASS;
  if (!this->ready_)
    ESP_LOGE(TAG, "image pipeline not started: no memory for the frame pool / download task (free %u B)",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  for (int i = 0; i < n; i++) {
    // address and settings first: the source decides what the slot shows
    if (this->url_[i] != nullptr)
      this->url_[i]->restore(this->initial_url_);
    for (auto *num : this->numbers_[i])
      if (num != nullptr)
        num->restore();
    if (this->skip_[i] != nullptr) {
      bool v = true;
      auto st = this->skip_[i]->get_initial_state_with_restore_mode();
      if (st.has_value())
        v = *st;
      this->skip_[i]->publish_state(v);
      this->on_skip(i, v);
    }
    if (this->select_[i] != nullptr)
      this->on_source(i, this->select_[i]->restore(), false);
  }
}

void Bwry22Content::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Image pipeline (content_sources):\n"
                "  Slots: %d, frame buffers: %d x %d B, fetch timeout: %" PRIu32 " ms\n"
                "  Download task: stack %" PRIu32 " B, priority %u, %s",
                this->pipe_.slots(), this->pipe_.pool_size(), bwry22_image::FRAME_BYTES, this->timeout_ms_,
                TASK_STACK, (unsigned) TASK_PRIO, this->ready_ ? "running" : "NOT STARTED (no memory)");
}

void Bwry22Content::set_status_(int idx, const char *msg) {
  text_sensor::TextSensor *s = this->status_[idx];
  if (s != nullptr && s->state != msg)
    s->publish_state(msg);
}

int Bwry22Content::local_hour_() {
#ifdef USE_TIME
  time::RealTimeClock *t = this->controller_ != nullptr ? this->controller_->get_time() : nullptr;
  if (t != nullptr) {
    const ESPTime now = t->now();
    if (now.is_valid())
      return now.hour;
  }
#endif
  return -1;  // no clock: the hours window does not block
}

void Bwry22Content::drop_frame_(int idx) {
  Slot &s = this->pipe_.slot(idx);
  if (s.buf >= 0)
    this->pipe_.release(s.buf);
}

void Bwry22Content::changed_(int idx) {
  this->gen_[idx]++;  // a download running for the old address / source is discarded
  this->drop_frame_(idx);
  this->pipe_.invalidate(idx);
}

void Bwry22Content::request_(int idx) {
  const Slot &s = this->pipe_.slot(idx);
  if (s.source == SRC_TEXT) {
    this->set_status_(idx, "Źródło: Tekst - wybierz Dashboard albo Grafika");
  } else if (!s.url_valid) {
    this->set_status_(idx, "Błąd: adres musi zaczynać się od http:// lub https://");
  } else if (!s.enabled) {
    this->set_status_(idx, "Wolny slot - brak wyświetlacza");
  } else if (this->pipe_.request(idx)) {
    if (!s.active)
      this->set_status_(idx, "W kolejce");
  }
}

void Bwry22Content::on_source(int idx, uint8_t source, bool user) {
  if (idx < 0 || idx >= this->pipe_.slots() || source >= SRC_COUNT)
    return;
  Slot &s = this->pipe_.slot(idx);
  s.source = source;
  if (!user) {  // boot: the first image is fetched by the periodic part (no manual priority)
    if (source != SRC_TEXT)
      this->set_status_(idx, s.url_valid ? "Czeka na pierwsze pobranie"
                                      : "Błąd: adres musi zaczynać się od http:// lub https://");
    return;
  }
  this->changed_(idx);
  Bwry22Node *n = this->nodes_[idx];
  if (source == SRC_TEXT) {
    this->set_status_(idx, "Źródło: Tekst (bez pobierania)");
    if (n != nullptr && n->is_assigned())
      n->content_changed();  // back to the 3-line layout
    return;
  }
  this->request_(idx);  // the display keeps its picture until the new image arrives
}

void Bwry22Content::on_url(int idx, const std::string &url, bool user) {
  if (idx < 0 || idx >= MAX_SLOTS)
    return;
  this->urls_[idx] = url;
  if (idx >= this->pipe_.slots())
    return;
  Slot &s = this->pipe_.slot(idx);
  s.url_valid = url_ok(url.c_str());
  if (!user)
    return;
  this->changed_(idx);
  if (s.source != SRC_TEXT)
    this->request_(idx);
}

const char *Bwry22Content::export_source(int idx) const {
  static const char *const NAMES[SRC_COUNT] = {"text", "dashboard", "picture"};  // = integration SOURCES
  if (idx < 0 || idx >= this->pipe_.slots() || this->pipe_.slot(idx).source >= SRC_COUNT)
    return "text";
  return NAMES[this->pipe_.slot(idx).source];
}

std::string Bwry22Content::export_url(int idx) const {
  return idx >= 0 && idx < MAX_SLOTS ? this->urls_[idx] : std::string();
}

uint16_t Bwry22Content::export_period(int idx) const {
  return idx >= 0 && idx < this->pipe_.slots() ? this->pipe_.slot(idx).interval_min : 0;
}

void Bwry22Content::on_number(int idx, uint8_t kind, float value) {
  if (idx < 0 || idx >= this->pipe_.slots() || std::isnan(value))
    return;
  Slot &s = this->pipe_.slot(idx);
  const int v = (int) lroundf(value);
  switch (kind) {
    case CN_INTERVAL:
      s.interval_min = (uint16_t) (v < 0 ? 0 : v);
      break;
    case CN_FROM_HOUR:
      s.hour_from = (uint8_t) (v < 0 ? 0 : v % 24);
      break;
    case CN_TO_HOUR:
      s.hour_to = (uint8_t) (v < 0 ? 0 : v % 24);
      break;
    default:
      break;
  }
}

void Bwry22Content::on_skip(int idx, bool on) {
  if (idx >= 0 && idx < this->pipe_.slots())
    this->pipe_.slot(idx).skip_unchanged = on;
}

void Bwry22Content::on_render_pressed(int idx) {
  if (idx < 0 || idx >= this->pipe_.slots())
    return;
  this->request_(idx);
}

bool Bwry22Content::render(Bwry22Node *node) {
  const int idx = node->get_index();
  if (idx < 0 || idx >= this->pipe_.slots())
    return false;
  Slot &s = this->pipe_.slot(idx);
  if (s.source == SRC_TEXT)
    return false;  // built-in / lambda layout
  if (s.buf >= 0) {
    const int b = s.buf;
    node->submit_image(this->frame_(b), s.crc);
    // taken over (committed for the next check-in) -> the pool buffer is free; held back by the min refresh
    // interval -> it stays until the slot renders again
    if (node->has_commit() && node->committed_crc() == s.crc)
      this->pipe_.release(b);
    return true;
  }
  if (s.have_crc && node->has_commit() && node->committed_crc() == s.crc)
    node->resubmit_committed();  // e.g. "Refresh display": offer the same picture again
  // no image yet (or only an error): the display keeps what it shows
  return true;
}

void Bwry22Content::loop() {
  if (!this->ready_)
    return;
  Done d;
  while (xQueueReceive(this->done_q_, &d, 0) == pdTRUE) {
    this->busy_ = false;
    this->busy_slot_ = -1;
    this->finish_(d);
  }
  const uint32_t now = millis();
  if (now - this->last_tick_ms_ < 1000)
    return;
  this->last_tick_ms_ = now;
  for (int i = 0; i < this->pipe_.slots(); i++) {
    Slot &s = this->pipe_.slot(i);
    const bool en = this->nodes_[i] != nullptr && this->nodes_[i]->is_assigned();
    if (en && !s.enabled)
      s.fetched = false;  // display (re)added: first image right away
    s.enabled = en;
    if (!en && s.buf >= 0)
      this->pipe_.release(s.buf);  // slot freed while a frame waited for it
  }
#ifdef USE_NETWORK
  if (!network::is_connected())
    return;
#endif
  this->pipe_.tick(now, this->local_hour_(), [this](int i) -> int64_t {
    return this->controller_ != nullptr ? this->controller_->content_next_in_ms(i) : -1;
  });
  this->start_next_(now);
}

void Bwry22Content::start_next_(uint32_t now) {
  if (this->busy_)
    return;
  int buf = -1;
  const int i = this->pipe_.next_job(false, &buf);
  if (i < 0)
    return;
  char msg[120];
  const size_t blk = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (blk < HEAP_BLOCK_MIN) {
    this->pipe_.finished(i, buf, R_ERR_MEMORY, 0, now, now);
    this->errors_++;
    snprintf(msg, sizeof(msg), "Za mało pamięci: największy blok %u kB (potrzeba %u kB), ponowienie za 5 min",
             (unsigned) (blk / 1024), (unsigned) (HEAP_BLOCK_MIN / 1024));
    this->set_status_(i, msg);
    ESP_LOGW(TAG, "slot %d: %s", i + 1, msg);
    return;
  }
  Job j{};
  j.slot = (int8_t) i;
  j.buf = (int8_t) buf;
  j.gen = this->gen_[i];
  j.timeout_ms = this->timeout_ms_;
  strncpy(j.url, this->urls_[i].c_str(), URL_MAX);
  j.url[URL_MAX] = 0;
  if (xQueueSend(this->job_q_, &j, 0) != pdTRUE) {  // cannot happen (one job at a time); keep the queue moving
    this->pipe_.finished(i, buf, R_ERR_MEMORY, 0, now, now);
    return;
  }
  this->busy_ = true;
  this->busy_slot_ = i;
  this->busy_start_ms_ = now;
  this->set_status_(i, "Pobieranie...");
  ESP_LOGD(TAG, "slot %d: download started (buffer %d)", i + 1, buf);
}

static const char *result_text(uint8_t r) {
  switch (r) {
    case R_ERR_CONNECT:
      return "brak połączenia";
    case R_ERR_HTTP:
      return "odpowiedź HTTP";
    case R_ERR_DECODE:
      return "to nie jest poprawny PNG";
    case R_ERR_TOO_BIG:
      return "obraz za duży";
    case R_ERR_TIMEOUT:
      return "przekroczony czas";
    case R_ERR_MEMORY:
      return "za mało pamięci";
    default:
      return "błąd";
  }
}

void Bwry22Content::finish_(const Done &d) {
  const uint32_t now = millis();
  const int i = d.slot;
  if (i < 0 || i >= this->pipe_.slots())
    return;
  Slot &s = this->pipe_.slot(i);
  if (d.gen != this->gen_[i]) {
    // address / source changed while downloading: drop the result, fetch again for the new settings
    this->pipe_.finished(i, d.buf, R_ERR_CONNECT, 0, this->busy_start_ms_, now);
    this->pipe_.invalidate(i);
    if (s.source != SRC_TEXT)
      this->request_(i);
    return;
  }
  const Delivery dl = this->pipe_.finished(i, d.buf, (Result) d.result, d.crc, this->busy_start_ms_, now);
  const unsigned heap_kb = (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024);
  const unsigned blk_kb = (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024);
  char msg[200];
  if (dl == DLV_NONE) {
    this->errors_++;
    char why[64];
    if (d.result == R_ERR_HTTP)
      snprintf(why, sizeof(why), "HTTP %d", d.http);
    else if (d.result == R_ERR_DECODE && d.detail[0] != 0)
      snprintf(why, sizeof(why), "PNG: %s", d.detail);
    else
      snprintf(why, sizeof(why), "%s", result_text(d.result));
    snprintf(msg, sizeof(msg), "Błąd pobierania: %s (%" PRIu32 " z rzędu), ponowienie za 5 min, heap %u kB / blok %u kB",
             why, s.fails, heap_kb, blk_kb);
    this->set_status_(i, msg);
    ESP_LOGW(TAG, "slot %d: %s (err 0x%x, %" PRIu32 " B) - the display keeps the last image", i + 1, msg, d.err,
             d.bytes);
    return;
  }
  this->downloads_++;
  char scaled[32] = "";
  if (d.width != (uint32_t) bwry22_image::LAND_W || d.height != (uint32_t) bwry22_image::LAND_H)
    snprintf(scaled, sizeof(scaled), ", skalowano z %" PRIu32 "x%" PRIu32, d.width, d.height);
  snprintf(msg, sizeof(msg), "OK %s, %.1f s, crc %08" PRIx32 ", heap %u kB / blok %u kB%s",
           dl == DLV_SAME ? "bez zmian" : "nowy obraz", d.ms / 1000.0f, d.crc, heap_kb, blk_kb, scaled);
  this->set_status_(i, msg);
  ESP_LOGI(TAG, "slot %d: %s (%" PRIu32 " B)", i + 1, msg, d.bytes);
  if (dl != DLV_NEW)
    return;
  Bwry22Node *n = this->nodes_[i];
  if (n == nullptr || !n->is_assigned()) {
    this->pipe_.release(d.buf);
    return;
  }
  if (!s.skip_unchanged)
    n->force_next();  // "Skip unchanged" off: offer the frame even when the display already shows it
  n->content_changed();  // render -> render() hands the pool frame to the slot
}

// ---------------------------------------------------------------- download task (no ESPHome state touched here)
void Bwry22Content::task_entry_(void *arg) {
  auto *self = static_cast<Bwry22Content *>(arg);
  static Job job;
  static Done done;
  for (;;) {
    if (xQueueReceive(self->job_q_, &job, portMAX_DELAY) != pdTRUE)
      continue;
    memset(&done, 0, sizeof(done));
    self->fetch_(job, &done);
    xQueueSend(self->done_q_, &done, portMAX_DELAY);
  }
}

void Bwry22Content::fetch_(const Job &job, Done *d) {
  d->slot = job.slot;
  d->buf = job.buf;
  d->gen = job.gen;
  d->result = R_ERR_CONNECT;
  const uint32_t t0 = millis();
  uint8_t *frame = this->frame_(job.buf);  // owned by this download until the result is taken by the loop

  esp_http_client_config_t cfg = {};
  cfg.url = job.url;
  cfg.method = HTTP_METHOD_GET;
  cfg.timeout_ms = (int) job.timeout_ms;
  cfg.buffer_size = 1024;
  cfg.buffer_size_tx = 512;
  cfg.disable_auto_redirect = true;
  cfg.keep_alive_enable = false;
  cfg.user_agent = "BWRY22-controller";
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (c == nullptr) {
    d->result = R_ERR_MEMORY;
    return;
  }
  bwry22_png::FrameDecoder dec;
  esp_err_t err = esp_http_client_open(c, 0);
  if (err != ESP_OK) {
    d->err = err;
    d->result = (err == ESP_ERR_HTTP_EAGAIN || err == ESP_ERR_TIMEOUT) ? R_ERR_TIMEOUT : R_ERR_CONNECT;
  } else {
    const int64_t len = esp_http_client_fetch_headers(c);
    d->http = esp_http_client_get_status_code(c);
    if (len < 0 && d->http == 0) {
      d->err = (int) len;
      d->result = R_ERR_TIMEOUT;
    } else if (d->http != 200) {
      d->result = R_ERR_HTTP;
    } else if (len > (int64_t) MAX_BYTES) {
      d->result = R_ERR_TOO_BIG;
    } else if (!dec.begin(frame)) {
      d->result = R_ERR_MEMORY;
    } else {
      uint8_t chunk[READ_CHUNK];
      const uint32_t deadline_ms = job.timeout_ms * 2;  // whole transfer (every read also has timeout_ms)
      d->result = R_FRAME_OK;
      for (;;) {
        const int n = esp_http_client_read(c, reinterpret_cast<char *>(chunk), sizeof(chunk));
        if (n < 0) {
          d->err = n;
          d->result = n == -ESP_ERR_HTTP_EAGAIN ? R_ERR_TIMEOUT : R_ERR_CONNECT;
          break;
        }
        if (n == 0)
          break;  // end of body (or connection closed: checked by dec.done() below)
        d->bytes += (uint32_t) n;
        if (d->bytes > MAX_BYTES) {
          d->result = R_ERR_TOO_BIG;
          break;
        }
        if (!dec.feed(chunk, (size_t) n)) {
          const char *e = dec.error();
          d->result = (e != nullptr && strstr(e, "emory") != nullptr) ? R_ERR_MEMORY : R_ERR_DECODE;
          if (e != nullptr)
            snprintf(d->detail, sizeof(d->detail), "%s", e);
          break;
        }
        if (dec.done())
          break;
        if (millis() - t0 > deadline_ms) {
          d->result = R_ERR_TIMEOUT;
          break;
        }
        vTaskDelay(1);  // decoding is CPU work: let the loop, Wi-Fi and IDLE run between chunks
      }
      if (d->result == R_FRAME_OK && !dec.done()) {
        d->result = R_ERR_DECODE;
        snprintf(d->detail, sizeof(d->detail), "niepełny plik (%" PRIu32 " B)", d->bytes);
      }
      d->width = dec.width();
      d->height = dec.height();
    }
  }
  dec.end();  // frees pngle (~45 KB) before the result goes back
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  if (d->result == R_FRAME_OK)
    d->crc = bwry22_image::crc32_ieee(frame, bwry22_image::FRAME_BYTES);
  d->ms = millis() - t0;
}

}  // namespace bwry22
}  // namespace esphome

#endif  // USE_BWRY22_CONTENT
