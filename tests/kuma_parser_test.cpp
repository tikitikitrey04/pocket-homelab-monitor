#include "kuma_parser.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

using namespace pocket_monitor;

struct StringReader {
  explicit StringReader(const std::string &text) : text(text) {}
  int peek() { return position == text.size() ? -1 : static_cast<unsigned char>(text[position]); }
  int read() { int c = peek(); if (c >= 0) ++position; return c; }
  size_t readBytes(char *out, size_t size) {
    size_t n = 0;
    for (; n < size; ++n) { int c = read(); if (c < 0) break; out[n] = static_cast<char>(c); }
    return n;
  }
  const std::string &text;
  size_t position{0};
};

static unsigned checks = 0;
static size_t highest_peak = 0;
static void require(bool value, const char *message) {
  ++checks;
  if (!value) throw std::runtime_error(message);
}
static std::string load(const std::string &path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("Fixture file unavailable");
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
static bool metadata(const std::string &text, ServiceCache &cache) {
  StringReader reader(text);
  const char *error = nullptr;
  size_t peak = 0;
  bool ok = parse_metadata(reader, cache, error, peak);
  highest_peak = std::max(highest_peak, peak);
  require(peak <= KUMA_JSON_BUDGET, "Metadata allocation budget exceeded");
  require(ok || error, "Missing metadata error diagnosis");
  return ok;
}
static bool heartbeat(const std::string &text, ServiceCache &cache) {
  StringReader reader(text);
  const char *error = nullptr;
  size_t peak = 0;
  bool ok = parse_heartbeats(reader, cache, error, peak);
  highest_peak = std::max(highest_peak, peak);
  require(peak <= KUMA_JSON_BUDGET, "Heartbeat allocation budget exceeded");
  require(ok || error, "Missing heartbeat error diagnosis");
  return ok;
}
static void unchanged(const ServiceCache &a, const ServiceCache &b) {
  require(a.count == b.count, "Failure changed monitor count");
  for (size_t i = 0; i < a.count; ++i) {
    require(a.monitors[i].id == b.monitors[i].id, "Failure changed monitor ID");
    require(a.monitors[i].status == b.monitors[i].status, "Failure changed service status");
    require(!std::strcmp(a.monitors[i].name, b.monitors[i].name), "Failure changed service name");
    require(!std::strcmp(a.monitors[i].heartbeat, b.monitors[i].heartbeat), "Failure changed heartbeat");
  }
}

int main(int argc, char **argv) {
  try {
    require(argc >= 2, "Fixture directory argument required");
    const std::string directory = argv[1];
    ServiceCache cache;
    require(metadata(load(directory + "/metadata.json"), cache), "Representative metadata rejected");
    require(cache.count == 6 && cache.metadata_valid, "Dynamic monitor discovery failed");
    require(heartbeat(load(directory + "/heartbeat.json"), cache), "Representative heartbeats rejected");
    cache.succeeded();
    require(cache.monitors[0].status == ServiceStatus::UP, "Newest timestamp was not selected");
    require(cache.monitors[1].status == ServiceStatus::DOWN, "DOWN mapping failed");
    require(cache.monitors[2].status == ServiceStatus::PENDING, "PENDING mapping failed");
    require(cache.monitors[3].status == ServiceStatus::MAINTENANCE, "MAINTENANCE mapping failed");
    require(cache.monitors[4].status == ServiceStatus::UNKNOWN, "Empty list must be UNKNOWN");
    require(cache.monitors[5].status == ServiceStatus::UNKNOWN, "Unrecognized code must be UNKNOWN");
    require(!std::strcmp(cache.aggregate(), "DEGRADED"), "Aggregate priority failed");
    require(std::strstr(cache.monitors[3].name, "\xe2\x9c\x93"), "Escaped Unicode name not decoded");

    const ServiceCache good = cache;
    const char *bad_heartbeats[] = {
      "{", "{\"heartbeatList\":", "{\"heartbeatList\":{\"101\":[{\"status\":1,\"time\":\"2026-12-25 12:00:01\"}]}",
      "{\"heartbeatList\":{}} trailing", "{\"heartbeatList\":null}", "{\"heartbeatList\":{\"101\":null}}",
      "{\"heartbeatList\":{\"101\":[null]}}", "{\"heartbeatList\":{\"101\":[{\"status\":1}]}}",
      "{\"heartbeatList\":{\"101\":[{\"status\":1,\"time\":\"2026-02-30 00:00:00\"}]}}",
      "{\"heartbeatList\":{},\"heartbeatList\":{}}", "{\"heartbeatList\":{\"101\":[],\"101\":[]}}",
      "{\"heartbeatList\":{\"bad-id\":[]}}", "{\"uptimeList\":{}}",
      "{\"heartbeatList\":{\"101\":[{\"status\":1,\"time\":\"2026-12-25 12:00:01\"},]}}"
    };
    for (const char *text : bad_heartbeats) {
      require(!heartbeat(text, cache), "Malformed heartbeat fixture was accepted");
      unchanged(cache, good);
    }
    const char *bad_metadata[] = {
      "{", "{\"publicGroupList\":null}", "{\"publicGroupList\":[{\"monitorList\":[{\"name\":\"Missing ID\"}]}]}",
      "{\"publicGroupList\":[{\"monitorList\":[{\"id\":0,\"name\":\"Zero\"}]}]}",
      "{\"publicGroupList\":[{\"monitorList\":[{\"id\":true,\"name\":\"Bool\"}]}]}",
      "{\"publicGroupList\":[{\"monitorList\":[{\"id\":1,\"name\":\"A\"},{\"id\":1,\"name\":\"B\"}]}]}",
      "{\"publicGroupList\":[]} garbage"
    };
    for (const char *text : bad_metadata) {
      require(!metadata(text, cache), "Invalid metadata fixture was accepted");
      unchanged(cache, good);
    }
    cache.failed();
    require(cache.stale && cache.had_success, "Failed request must mark the last snapshot stale");
    unchanged(cache, good);
    require(heartbeat("{\"heartbeatList\":{}}", cache), "Missing heartbeat IDs should produce UNKNOWN");
    for (size_t i = 0; i < cache.count; ++i) require(cache.monitors[i].status == ServiceStatus::UNKNOWN, "Missing ID became DOWN");
    require(!std::strcmp(cache.aggregate(), "UNKNOWN"), "All missing data must not imply DOWN");
    require(heartbeat("{\"version\":1,\"heartbeatList\":{},\"label\":\"done\",\"online\":false,\"nothing\":null}", cache), "Unrelated scalar fields broke stream framing");
    require(heartbeat("{\"heartbeatList\":{\"101\":[{\"status\":\"1\",\"time\":\"2026-12-25 12:00:01\"}]}}", cache), "Unknown status type rejected whole response");
    require(cache.monitors[0].status == ServiceStatus::UNKNOWN, "String status silently coerced to UP");

    cache = good;
    require(metadata("{\"publicGroupList\":[{\"monitorList\":[{\"id\":101,\"name\":\"Renamed\"},{\"id\":200,\"name\":\"New\"}]}]}", cache), "Metadata refresh failed");
    require(cache.count == 2 && cache.monitors[0].status == ServiceStatus::UP && cache.monitors[1].status == ServiceStatus::UNKNOWN, "Metadata refresh did not preserve statuses by ID");
    std::string overlong = "{\"publicGroupList\":[{\"monitorList\":[{\"id\":1,\"name\":\"" + std::string(97, 'x') + "\"}]}]}";
    require(!metadata(overlong, cache), "Overlong name was silently truncated");
    std::string many = "{\"publicGroupList\":[{\"monitorList\":[";
    for (unsigned i = 1; i <= 17; ++i) many += (i == 1 ? "" : ",") + std::string("{\"id\":") + std::to_string(i) + ",\"name\":\"M\"}";
    many += "]}]}";
    require(!metadata(many, cache), "Monitor capacity was silently truncated");
    std::string deep = "{\"heartbeatList\":{},\"ignored\":" + std::string(30, '[') + "0" + std::string(30, ']') + "}";
    require(!heartbeat(deep, cache), "Nesting limit not enforced");
    uint32_t id;
    require(!monitor_id("4294967296", id) && !monitor_id("-1", id), "Monitor ID overflow accepted");
    require(monitor_id("4294967295", id), "Valid uint32 monitor ID rejected");
    JsonBudget budget;
    void *block = budget.allocate(KUMA_JSON_BUDGET);
    require(block && !budget.allocate(1), "JSON memory ceiling not enforced");
    require(!budget.reallocate(block, KUMA_JSON_BUDGET + 1), "JSON realloc ceiling not enforced");
    budget.deallocate(block);

    if (argc == 4) {
      ServiceCache actual;
      require(metadata(load(argv[2]), actual), "Captured Mac metadata failed");
      require(actual.count > 0, "Captured metadata contains no monitors");
      require(heartbeat(load(argv[3]), actual), "Captured 400-heartbeat response failed");
      std::cout << "Captured API payloads: parsed successfully; service names not printed.\n";
    }
    std::cout << "PASS: " << checks << " checks; peak ArduinoJson allocation " << highest_peak
              << " / " << KUMA_JSON_BUDGET << " bytes (host measurement).\n";
  } catch (const std::exception &error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
