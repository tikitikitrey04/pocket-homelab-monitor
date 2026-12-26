#pragma once

#include "kuma_parser.h"
#include "kuma_freshness.h"
#include "kuma_reader.h"
#include "kuma_vpn_diagnostics.h"
#include "esphome/core/log.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>
#include <cstdio>
#include <ctime>
#include <strings.h>

namespace pocket_monitor {

constexpr uint32_t KUMA_POLL_MS = 10000;
constexpr uint32_t KUMA_METADATA_MS = 15 * 60 * 1000;
constexpr size_t KUMA_METADATA_LIMIT = 8192;
constexpr size_t KUMA_HEARTBEAT_LIMIT = 131072;
constexpr uint32_t KUMA_HEAP_CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

struct RequestReport {
  int http_status{0};
  esp_err_t sdk_error{ESP_OK}, transport_error{ESP_OK};
  int socket_errno{0}, tls_error{0}, tls_flags{0};
  const char *phase{"init"};
  size_t bytes{0}, json_peak{0};
  uint32_t duration_ms{0}, connect_ms{0}, heap_before{0}, heap_after{0}, largest_before{0}, largest_after{0};
  bool attempted{false}, success{false};
  PollFailure failure{PollFailure::UNREACHABLE};
  char error[96]{};
};

struct IdfBodyTransport {
  esp_http_client_handle_t client;
  int64_t started;
  const std::atomic<bool> &connected;
  int read(char *buffer, size_t size) { return esp_http_client_read(client, buffer, static_cast<int>(size)); }
  bool complete() const { return esp_http_client_is_complete_data_received(client); }
  bool ready() const { return connected.load(std::memory_order_relaxed); }
  uint32_t elapsed_ms() const { return static_cast<uint32_t>((esp_timer_get_time() - started) / 1000); }
};

class KumaClient {
 public:
  void configure(const char *base, const char *slug) {
    // URLs are configuration literals. Forbid credentials and redirects; no
    // authentication is required by these status-page endpoints.
    const size_t length = std::strlen(base);
    bool valid_slug = *slug != '\0';
    for (const char *p = slug; *p; ++p)
      if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) valid_slug = false;
    if ((!std::strncmp(base, "http://", 7) || !std::strncmp(base, "https://", 8)) &&
        !std::strchr(base, '@') && !std::strchr(base, '?') && !std::strchr(base, '#') && valid_slug && length < 180) {
      const int trimmed = static_cast<int>(length - (length && base[length - 1] == '/'));
      int a = std::snprintf(metadata_url_, sizeof(metadata_url_), "%.*s/api/status-page/%s", trimmed, base, slug);
      int b = std::snprintf(heartbeat_url_, sizeof(heartbeat_url_), "%.*s/api/status-page/heartbeat/%s", trimmed, base, slug);
      configured_ = a > 0 && a < static_cast<int>(sizeof(metadata_url_)) && b > 0 && b < static_cast<int>(sizeof(heartbeat_url_));
    }
    if (!configured_) ESP_LOGE("pocket.kuma", "Invalid/overlong Kuma URL or status-page slug; polling disabled.");
    else {
      kuma_vpn_diagnostics().configure(base);
      ESP_LOGI("pocket.kuma", "HTTP timing: connect_timeout_ms=%u io_timeout_ms=%u request_deadline_ms=%u; one polling job at a time.",
               static_cast<unsigned>(KUMA_CONNECT_TIMEOUT_MS), static_cast<unsigned>(KUMA_IO_TIMEOUT_MS),
               static_cast<unsigned>(KUMA_DEADLINE_MS));
    }
  }

  // Called only by the ESPHome main loop. SDK I/O and JSON parsing never run here.
  void tick(bool wifi, bool vpn) {
    if (!configured_) return;
    kuma_vpn_diagnostics().poll();
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const uint32_t now = static_cast<uint32_t>(now_ms);
    const bool connected = wifi && vpn;
    ready_.store(connected, std::memory_order_relaxed);
    const auto previous_state = snapshots_.state();
    if (snapshots_.observe_connectivity(wifi, vpn)) {
      if (!connected) {
        ESP_LOGW("pocket.kuma", "Connectivity: Wi-Fi=%s VPN=%s; retaining the last complete snapshot.", wifi ? "UP" : "DOWN", vpn ? "UP" : "DOWN");
      } else {
        ESP_LOGI("pocket.kuma", "Wi-Fi and Tailscale ready; awaiting a successful complete poll before LIVE.");
        poll_immediately_ = true;
      }
      print_freshness_change_(previous_state);
      print_cache_(now_ms);
    }
    if (done_.exchange(false, std::memory_order_acquire)) {
      busy_ = false;
      kuma_vpn_diagnostics().request("after poll");
      const auto before_cycle = snapshots_.state();
      const bool current = connected && job_.cycle.generation == snapshots_.generation();
      if (current && job_.metadata.success) {
        catalog_.update(job_.cache);
        metadata_ms_ = now;
      }
      const bool published = snapshots_.complete_cycle(job_.cache, job_.cycle);
      print_freshness_change_(before_cycle);
      print_request_("metadata", job_.metadata);
      print_request_("heartbeat", job_.heartbeat);
      if (!current) {
        ESP_LOGW("pocket.kuma", "Discarded response from an earlier connectivity generation.");
      } else if (!published) {
        ESP_LOGW("pocket.kuma", "Polling cycle failed; last complete snapshot and timestamps preserved.");
        if (job_.metadata.success) ESP_LOGI("pocket.kuma", "Metadata catalog cached privately; no partial service snapshot published.");
      }
      print_cache_(now_ms);
    }
    if (now - last_print_ms_ >= KUMA_POLL_MS) {
      if (!connected)
        ESP_LOGW("pocket.kuma", "No poll: Wi-Fi=%s VPN=%s; retaining stale snapshot.", wifi ? "UP" : "DOWN", vpn ? "UP" : "DOWN");
      print_cache_(now_ms);
    }
    if (!connected) return;
    if (busy_) return;
    if (!worker_) {
      if (worker_failed_ && now - worker_attempt_ms_ < 30000) return;
      worker_attempt_ms_ = now;
      if (xTaskCreate(worker_entry_, "kuma_http", 8192, this, 1, &worker_) != pdPASS) {
        worker_ = nullptr;
        worker_failed_ = true;
        const auto before_fault = snapshots_.state();
        snapshots_.local_fault();
        print_freshness_change_(before_fault);
        ESP_LOGE("pocket.kuma", "Could not allocate 8 KiB HTTP worker stack; retrying in 30 seconds.");
        print_cache_(now_ms);
        return;
      }
      worker_failed_ = false;
    }
    if (!poll_immediately_ && now - last_poll_ms_ < KUMA_POLL_MS) return;
    job_.metadata = RequestReport{};
    job_.heartbeat = RequestReport{};
    catalog_.prepare(job_.cache, snapshots_.snapshot());
    job_.cycle = PollCycle{};
    job_.cycle.metadata_required = !catalog_.valid() || now - metadata_ms_ >= KUMA_METADATA_MS;
    job_.cycle.generation = snapshots_.generation();
    busy_ = true;
    poll_immediately_ = false;
    last_poll_ms_ = now;
    kuma_vpn_diagnostics().request("before poll");
    xTaskNotifyGive(worker_);
  }

  // Future displays can read this snapshot from the main loop, never the worker.
  const ServiceCache &cache() const { return snapshots_.snapshot(); }
  const SnapshotStore &freshness() const { return snapshots_; }

 private:
  struct Job {
    ServiceCache cache;
    ServiceCache candidate;  // Separate staging: malformed/incomplete HTTP cannot publish parsed data.
    RequestReport metadata, heartbeat;
    PollCycle cycle;
  };
  struct Headers { bool json{false}; bool encoded{false}; };

  static esp_err_t header_event_(esp_http_client_event_t *event) {
    auto *headers = static_cast<Headers *>(event->user_data);
    if (event->event_id == HTTP_EVENT_ON_HEADER) {
      if (!strcasecmp(event->header_key, "Content-Type"))
        headers->json = !strncasecmp(event->header_value, "application/json", 16) &&
                        (event->header_value[16] == '\0' || event->header_value[16] == ';' || event->header_value[16] == ' ');
      if (!strcasecmp(event->header_key, "Content-Encoding"))
        headers->encoded = strcasecmp(event->header_value, "identity") != 0;
    }
    return ESP_OK;
  }
  static void parser_yield_() { vTaskDelay(1); }
  static void worker_entry_(void *context) {
    auto *self = static_cast<KumaClient *>(context);
    for (;;) {
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
      bool catalog_ok = self->job_.cache.metadata_valid;
      if (self->job_.cycle.metadata_required)
        catalog_ok = self->request_(true, self->job_.metadata);
      if (catalog_ok && self->ready_.load(std::memory_order_relaxed))
        self->request_(false, self->job_.heartbeat);
      auto &cycle = self->job_.cycle;
      cycle.metadata_ok = self->job_.metadata.success;
      cycle.heartbeat_ok = self->job_.heartbeat.success;
      cycle.metadata_failure = self->job_.metadata.failure;
      cycle.heartbeat_failure = self->job_.heartbeat.failure;
      cycle.completed_uptime_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
      const auto utc = std::time(nullptr);
      cycle.completed_utc_epoch_s = utc >= 1700000000 ? static_cast<int64_t>(utc) : 0;
      self->done_.store(true, std::memory_order_release);
    }
  }

  bool request_(bool metadata, RequestReport &report) {
    report.attempted = true;
    report.heap_before = heap_caps_get_free_size(KUMA_HEAP_CAPS);
    report.largest_before = heap_caps_get_largest_free_block(KUMA_HEAP_CAPS);
    const int64_t started = esp_timer_get_time();
    const char *error = nullptr;
    Headers headers;
    esp_http_client_config_t config{};
    config.url = metadata ? metadata_url_ : heartbeat_url_;
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = KUMA_CONNECT_TIMEOUT_MS;
    config.buffer_size = 512;
    config.buffer_size_tx = 512;
    config.disable_auto_redirect = true;
    config.event_handler = header_event_;
    config.user_data = &headers;
    config.crt_bundle_attach = esp_crt_bundle_attach;  // HTTPS remains verified if configured.
    auto client = esp_http_client_init(&config);
    if (!client) {
      error = "HTTP client allocation failed";
      report.failure = PollFailure::LOCAL_FAULT;
    }
    if (client) {
      esp_http_client_set_header(client, "Accept", "application/json");
      esp_http_client_set_header(client, "Accept-Encoding", "identity");
      esp_http_client_set_header(client, "Connection", "close");
      const size_t limit = metadata ? KUMA_METADATA_LIMIT : KUMA_HEARTBEAT_LIMIT;
      if (!ready_.load(std::memory_order_relaxed)) error = "Wi-Fi/VPN connectivity lost";
      else {
        report.phase = "connect";
        const int64_t connect_started = esp_timer_get_time();
        report.sdk_error = esp_http_client_open(client, 0);
        report.connect_ms = static_cast<uint32_t>((esp_timer_get_time() - connect_started) / 1000);
        if (report.sdk_error != ESP_OK) error = "HTTP connection failed or timed out";
        else {
          // Keep the existing short header/body wait after the longer TCP connect.
          report.sdk_error = esp_http_client_set_timeout_ms(client, KUMA_IO_TIMEOUT_MS);
          report.phase = "headers";
          if (report.sdk_error != ESP_OK) error = "Could not set HTTP read timeout";
          else if (esp_http_client_fetch_headers(client) < 0) error = "HTTP headers failed or timed out";
          else {
            report.http_status = esp_http_client_get_status_code(client);
            int64_t content_length = esp_http_client_get_content_length(client);
            if (report.http_status != 200) {
              error = "HTTP status is not 200 (redirects are not followed)";
              report.failure = http_failure(report.http_status);
            } else if (!headers.json || headers.encoded) {
              error = "Expected uncompressed application/json response";
              report.failure = PollFailure::INVALID_RESPONSE;
            } else if (content_length > static_cast<int64_t>(limit)) {
              error = "HTTP Content-Length exceeds configured byte limit";
              report.failure = PollFailure::INVALID_RESPONSE;
            }
            else {
              report.phase = "body/json";
              IdfBodyTransport transport{client, started, ready_};
              HttpBodyReader<IdfBodyTransport> reader(transport, limit);
              job_.candidate = job_.cache;
              const bool parsed = metadata ? parse_metadata(reader, job_.candidate, error, report.json_peak)
                                           : parse_heartbeats(reader, job_.candidate, error, report.json_peak, parser_yield_);
              report.bytes = reader.bytes();
              const bool chunked = esp_http_client_is_chunked_response(client);
              report.failure = body_failure(parsed, reader.error() != nullptr, reader.bytes() > limit,
                                            reader.transfer_complete(content_length, chunked));
              error = reader.validation_error(parsed, error, content_length, chunked);
              if (!ready_.load(std::memory_order_relaxed)) {
                error = "Wi-Fi/VPN connectivity lost";
                report.failure = PollFailure::UNREACHABLE;
              }
              if ((esp_timer_get_time() - started) / 1000 >= KUMA_DEADLINE_MS) {
                error = "HTTP request deadline exceeded";
                report.failure = PollFailure::UNREACHABLE;
              }
              if (!error) job_.cache = job_.candidate;
            }
          }
        }
      }
      if (error) {
        report.socket_errno = esp_http_client_get_errno(client);
        report.transport_error = esp_http_client_get_and_clear_last_tls_error(client, &report.tls_error, &report.tls_flags);
      }
      // Always clean up before measuring the post-request heap.
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
    }
    report.duration_ms = static_cast<uint32_t>((esp_timer_get_time() - started) / 1000);
    report.heap_after = heap_caps_get_free_size(KUMA_HEAP_CAPS);
    report.largest_after = heap_caps_get_largest_free_block(KUMA_HEAP_CAPS);
    report.success = error == nullptr;
    if (report.success) {
      report.phase = "complete";
      report.failure = PollFailure::NONE;
    }
    if (error) std::snprintf(report.error, sizeof(report.error), "%s", error);
    return report.success;
  }

  static void print_request_(const char *endpoint, const RequestReport &report) {
    if (!report.attempted) return;
    ESP_LOGI("pocket.kuma", "%s: %s | phase=%s connect_ms=%u HTTP=%d bytes=%u latency_ms=%u json_peak=%u B | heap=%u->%u largest=%u->%u B",
             endpoint, report.success ? "OK" : "FAILED", report.phase, static_cast<unsigned>(report.connect_ms), report.http_status,
             static_cast<unsigned>(report.bytes), static_cast<unsigned>(report.duration_ms), static_cast<unsigned>(report.json_peak),
             static_cast<unsigned>(report.heap_before), static_cast<unsigned>(report.heap_after),
             static_cast<unsigned>(report.largest_before), static_cast<unsigned>(report.largest_after));
    if (!report.success) ESP_LOGW("pocket.kuma", "%s error: %s | sdk=%s(0x%x) socket_errno=%d transport=%s(0x%x) tls_code=%d verify_flags=0x%x",
                                 endpoint, report.error, esp_err_to_name(report.sdk_error), static_cast<unsigned>(report.sdk_error),
                                 report.socket_errno, esp_err_to_name(report.transport_error), static_cast<unsigned>(report.transport_error),
                                 report.tls_error, static_cast<unsigned>(report.tls_flags));
  }
  void print_freshness_change_(FreshnessState before) const {
    if (before == snapshots_.state()) return;
    ESP_LOGI("pocket.kuma", "Freshness: %s -> %s | snapshot=%s", freshness_name(before),
             freshness_name(snapshots_.state()), snapshots_.live() ? "LIVE" : snapshots_.has_snapshot() ? "STALE" : "NONE");
  }
  void print_cache_(uint64_t now) {
    last_print_ms_ = static_cast<uint32_t>(now);
    if (!snapshots_.has_snapshot()) {
      ESP_LOGI("pocket.kuma", "Freshness=%s | snapshot=NONE service_health=UNKNOWN | last_success_age_ms=unavailable (no complete snapshot)",
               freshness_name(snapshots_.state()));
      return;
    }
    char utc[24] = "unsynchronized";
    if (snapshots_.last_success_utc_epoch_s())
      std::snprintf(utc, sizeof(utc), "%lld", static_cast<long long>(snapshots_.last_success_utc_epoch_s()));
    ESP_LOGI("pocket.kuma", "Freshness=%s | snapshot=%s | last_success_age_ms=%llu last_success_uptime_ms=%llu last_success_utc_epoch_s=%s",
             freshness_name(snapshots_.state()), snapshots_.live() ? "LIVE" : "STALE",
             static_cast<unsigned long long>(snapshots_.age_ms(now)),
             static_cast<unsigned long long>(snapshots_.last_success_uptime_ms()), utc);
    const auto &cache = snapshots_.snapshot();
    unsigned counts[5]{};
    for (size_t i = 0; i < cache.count; ++i) {
      const auto &monitor = cache.monitors[i];
      ++counts[static_cast<unsigned>(monitor.status)];
      ESP_LOGI("pocket.kuma", "%s [id=%u]: %s=%s | heartbeat=%s | %s", monitor.name,
               static_cast<unsigned>(monitor.id), snapshots_.live() ? "verified" : "last_known", status_name(monitor.status),
               monitor.heartbeat[0] ? monitor.heartbeat : "none", snapshots_.live() ? "LIVE" : "STALE");
    }
    ESP_LOGI("pocket.kuma", "Summary [%s]: %s | total=%u UP=%u DOWN=%u PENDING=%u MAINTENANCE=%u UNKNOWN=%u | freshness=%s",
             snapshots_.live() ? "VERIFIED" : "LAST_KNOWN_STALE", cache.aggregate(), static_cast<unsigned>(cache.count),
             counts[1], counts[0], counts[2], counts[3], counts[4], freshness_name(snapshots_.state()));
  }

  SnapshotStore snapshots_;
  MonitorCatalog catalog_;
  Job job_;
  std::atomic<bool> ready_{false}, done_{false};
  TaskHandle_t worker_{nullptr};
  char metadata_url_[256]{}, heartbeat_url_[256]{};
  uint32_t metadata_ms_{0}, last_poll_ms_{0}, worker_attempt_ms_{0}, last_print_ms_{0};
  bool configured_{false}, busy_{false}, poll_immediately_{true}, worker_failed_{false};
};

inline KumaClient &kuma() { static KumaClient client; return client; }

}  // namespace pocket_monitor
