#include "kuma_freshness.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

using namespace pocket_monitor;

static unsigned checks = 0;
static void require(bool ok, const char *message) {
  ++checks;
  if (!ok) throw std::runtime_error(message);
}
static std::string load(const std::string &path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("Fixture unavailable");
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
struct StringReader {
  const std::string &text;
  size_t position{0};
  int peek() const { return position < text.size() ? static_cast<unsigned char>(text[position]) : -1; }
  int read() { int c = peek(); if (c >= 0) ++position; return c; }
  size_t readBytes(char *out, size_t size) {
    size_t n = 0;
    for (; n < size; ++n) { int c = read(); if (c < 0) break; out[n] = static_cast<char>(c); }
    return n;
  }
};
static bool parse(bool metadata, const std::string &text, ServiceCache &cache) {
  StringReader reader{text};
  const char *error = nullptr;
  size_t peak = 0;
  return metadata ? parse_metadata(reader, cache, error, peak) : parse_heartbeats(reader, cache, error, peak);
}
static PollCycle success(const SnapshotStore &store, uint64_t uptime = 1000, int64_t utc = 1800000000) {
  PollCycle cycle;
  cycle.generation = store.generation();
  cycle.metadata_required = true;
  cycle.metadata_ok = cycle.heartbeat_ok = true;
  cycle.completed_uptime_ms = uptime;
  cycle.completed_utc_epoch_s = utc;
  return cycle;
}
static void unchanged(const SnapshotStore &store, const ServiceCache &before, uint64_t uptime = 1000, int64_t utc = 1800000000) {
  const auto &after = store.snapshot();
  require(after.count == before.count && after.metadata_valid == before.metadata_valid, "Failed poll changed published catalog");
  for (size_t i = 0; i < before.count; ++i) {
    require(after.monitors[i].id == before.monitors[i].id, "Failed poll changed monitor ID");
    require(!std::strcmp(after.monitors[i].name, before.monitors[i].name), "Failed poll changed monitor name");
    require(!std::strcmp(after.monitors[i].heartbeat, before.monitors[i].heartbeat), "Failed poll changed heartbeat");
    require(after.monitors[i].status == before.monitors[i].status, "Failed poll changed service health");
  }
  require(store.last_success_uptime_ms() == uptime && store.last_success_utc_epoch_s() == utc,
          "Failed poll changed success timestamps");
  require(store.has_snapshot() && store.stale() && after.stale && after.had_success,
          "Failed poll did not retain an explicitly stale snapshot");
}

int main(int argc, char **argv) {
  try {
    require(argc == 2, "Fixture directory required");
    ServiceCache complete;
    require(parse(true, load(std::string(argv[1]) + "/metadata.json"), complete), "Metadata fixture rejected");
    require(parse(false, load(std::string(argv[1]) + "/heartbeat.json"), complete), "Heartbeat fixture rejected");

    SnapshotStore store;
    require(store.state() == FreshnessState::UNKNOWN && !store.has_snapshot() && store.stale(), "Startup must be UNKNOWN with no snapshot");
    require(store.age_ms(12345) == 0 && !store.snapshot().had_success, "Startup must not claim successful data");
    store.observe_connectivity(false, false);
    require(store.state() == FreshnessState::WIFI_DISCONNECTED, "Wi-Fi loss takes precedence over VPN");
    store.observe_connectivity(true, false);
    require(store.state() == FreshnessState::VPN_DISCONNECTED, "Wi-Fi ready/VPN down must identify VPN loss");
    store.observe_connectivity(true, true);
    require(store.state() == FreshnessState::UNKNOWN && !store.live(), "Links alone cannot establish LIVE");

    auto cycle = success(store);
    cycle.heartbeat_ok = false;
    require(!store.complete_cycle(complete, cycle), "Initial partial poll incorrectly published");
    require(!store.has_snapshot() && store.snapshot().count == 0, "Partial initial poll exposed service data");
    require(store.state() == FreshnessState::KUMA_UNREACHABLE, "Initial transport failure classification incorrect");
    require(store.complete_cycle(complete, success(store)), "Complete initial poll not published");
    require(store.live() && !store.stale() && !store.snapshot().stale, "Complete poll must be LIVE");
    require(store.snapshot().count == 6 && store.age_ms(3500) == 2500, "Published snapshot or age incorrect");
    const ServiceCache saved = store.snapshot();

    ServiceCache partial = saved;
    partial.monitors[0].id = 999;
    std::strcpy(partial.monitors[0].name, "Renamed service");
    partial.monitors[0].status = ServiceStatus::DOWN;
    std::strcpy(partial.monitors[0].heartbeat, "2030-01-01 00:00:00");
    MonitorCatalog catalog;
    catalog.update(saved);
    catalog.update(partial);  // A successful metadata refresh can be cached privately.
    cycle = success(store, 5000);
    cycle.heartbeat_ok = false;
    require(!store.complete_cycle(partial, cycle), "Metadata-only success published a partial snapshot");
    unchanged(store, saved);
    ServiceCache staged;
    catalog.prepare(staged, store.snapshot());
    require(staged.monitors[0].id == 999 && !std::strcmp(staged.monitors[0].name, "Renamed service"), "Private catalog was not reused");
    require(staged.monitors[0].status == ServiceStatus::UNKNOWN, "New ID inherited unrelated last-known health");
    require(staged.monitors[1].status == saved.monitors[1].status, "Staging did not preserve health by monitor ID");
    unchanged(store, saved);

    cycle = success(store, 6000);
    cycle.metadata_ok = false;
    cycle.metadata_failure = PollFailure::INVALID_RESPONSE;
    require(!store.complete_cycle(partial, cycle), "Heartbeat success overrode required metadata failure");
    require(store.state() == FreshnessState::INVALID_RESPONSE, "Invalid required metadata reason lost");
    unchanged(store, saved);
    ServiceCache malformed = saved;
    require(!parse(false, "{\"heartbeatList\":", malformed), "Malformed heartbeat accepted");
    cycle = success(store, 7000);
    cycle.metadata_required = false;
    cycle.heartbeat_ok = false;
    cycle.heartbeat_failure = PollFailure::INVALID_RESPONSE;
    require(!store.complete_cycle(malformed, cycle), "Malformed heartbeat published");
    unchanged(store, saved);
    require(!store.observe_connectivity(true, true) && store.state() == FreshnessState::INVALID_RESPONSE,
            "Repeated ready observations erased the fault reason");
    require(store.age_ms(91000) == 90000, "Age did not grow during failures");

    cycle = success(store, 10000);
    cycle.metadata_required = false;
    cycle.metadata_ok = false;  // Cached metadata is sufficient when no refresh is due.
    require(store.complete_cycle(staged, cycle) && store.live(), "Cached catalog plus complete heartbeat did not recover LIVE");
    require(store.last_success_uptime_ms() == 10000 && store.snapshot().monitors[0].id == 999, "Recovery did not publish new snapshot atomically");
    const auto recovered = store.snapshot();
    auto old_cycle = success(store, 11000);
    store.observe_connectivity(true, false);
    require(store.state() == FreshnessState::VPN_DISCONNECTED, "VPN disconnect not immediately stale");
    unchanged(store, recovered, 10000);
    require(!store.complete_cycle(partial, old_cycle), "Disconnected result published");
    store.observe_connectivity(true, true);
    require(store.state() == FreshnessState::UNKNOWN && store.stale(), "Reconnect must await a new complete cycle");
    require(!store.complete_cycle(partial, old_cycle), "Old-generation response published after reconnect");
    unchanged(store, recovered, 10000);
    store.observe_connectivity(false, true);
    require(store.state() == FreshnessState::WIFI_DISCONNECTED, "Wi-Fi loss hidden by stale VPN-ready flag");
    store.fail(PollFailure::INVALID_RESPONSE);
    require(store.state() == FreshnessState::WIFI_DISCONNECTED, "Poll error overrode live connectivity loss");
    unchanged(store, recovered, 10000);

    store.observe_connectivity(true, true);
    store.local_fault();
    require(store.state() == FreshnessState::UNKNOWN && store.stale(), "Local worker failure should be UNKNOWN/stale");
    unchanged(store, recovered, 10000);
    cycle = success(store);
    cycle.heartbeat_ok = false;
    cycle.heartbeat_failure = PollFailure::LOCAL_FAULT;
    require(!store.complete_cycle(partial, cycle) && store.state() == FreshnessState::UNKNOWN, "Local HTTP allocation fault mislabeled as endpoint outage");

    // A valid complete acquisition can contain UNKNOWN service health.
    require(parse(false, "{\"heartbeatList\":{}}", staged), "Empty heartbeat lists rejected");
    cycle = success(store, (uint64_t{1} << 32) + 5000, 0);
    cycle.metadata_required = false;
    require(store.complete_cycle(staged, cycle) && store.live(), "Valid UNKNOWN services must not make acquisition stale");
    for (size_t i = 0; i < staged.count; ++i)
      require(store.snapshot().monitors[i].status == ServiceStatus::UNKNOWN, "Missing monitor heartbeat not UNKNOWN");
    require(store.last_success_utc_epoch_s() == 0, "Unsynchronized UTC must be unavailable");
    require(store.age_ms(cycle.completed_uptime_ms + (uint64_t{1} << 32) + 99) == (uint64_t{1} << 32) + 99,
            "Age wrapped at 49 days");
    SnapshotStore early;
    early.observe_connectivity(true, true);
    require(early.complete_cycle(complete, success(early, 0, 0)) && early.has_snapshot() && early.live(), "Success at monotonic zero treated as absent");
    require(early.age_ms(100) == 100, "Zero-time success age incorrect");
    auto invalid_catalog = complete;
    invalid_catalog.metadata_valid = false;
    require(!early.complete_cycle(invalid_catalog, success(early)) && early.state() == FreshnessState::INVALID_RESPONSE,
            "Incomplete catalog accepted as a complete snapshot");

    require(http_failure(200) == PollFailure::NONE, "HTTP 200 classification");
    require(http_failure(503) == PollFailure::UNREACHABLE, "HTTP 503 classification");
    require(http_failure(404) == PollFailure::INVALID_RESPONSE, "HTTP 404 classification");
    require(http_failure(302) == PollFailure::INVALID_RESPONSE, "Redirect classification");
    require(body_failure(true, false, false, true) == PollFailure::NONE, "Complete JSON classification");
    require(body_failure(false, false, false, false) == PollFailure::INVALID_RESPONSE, "Malformed JSON classification");
    require(body_failure(true, false, false, false) == PollFailure::INVALID_RESPONSE, "Unconfirmed transfer classification");
    require(body_failure(false, true, false, false) == PollFailure::UNREACHABLE, "Read timeout classification");
    require(body_failure(false, true, true, false) == PollFailure::INVALID_RESPONSE, "Oversized body classification");
    std::cout << "Kuma freshness tests: " << checks << " checks passed\n";
  } catch (const std::exception &e) {
    std::cerr << "FAILED: " << e.what() << '\n';
    return 1;
  }
}
