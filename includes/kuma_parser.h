#pragma once

#include <ArduinoJson.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace pocket_monitor {

constexpr size_t KUMA_MAX_MONITORS = 16;
constexpr size_t KUMA_NAME_BYTES = 96;
constexpr size_t KUMA_JSON_BUDGET = 8192;

enum class ServiceStatus : uint8_t { DOWN, UP, PENDING, MAINTENANCE, UNKNOWN };
inline const char *status_name(ServiceStatus status) {
  static const char *const names[] = {"DOWN", "UP", "PENDING", "MAINTENANCE", "UNKNOWN"};
  return names[static_cast<unsigned>(status)];
}

struct Monitor {
  uint32_t id{0};
  char name[KUMA_NAME_BYTES + 1]{};
  char heartbeat[40]{};
  ServiceStatus status{ServiceStatus::UNKNOWN};
};

struct ServiceCache {
  Monitor monitors[KUMA_MAX_MONITORS]{};
  size_t count{0};
  bool metadata_valid{false};
  bool stale{true};
  bool had_success{false};

  int find(uint32_t id) const {
    for (size_t i = 0; i < count; ++i)
      if (monitors[i].id == id) return static_cast<int>(i);
    return -1;
  }
  void failed() { stale = true; }  // Transport failure never changes a service's status.
  void succeeded() { stale = false; had_success = true; }
  const char *aggregate() const {
    unsigned counts[5]{};
    for (size_t i = 0; i < count; ++i) ++counts[static_cast<unsigned>(monitors[i].status)];
    if (!count) return "UNKNOWN";
    if (counts[0]) return "DEGRADED";
    if (counts[2]) return "PENDING";
    if (counts[4]) return "UNKNOWN";
    if (counts[3]) return "MAINTENANCE";
    return "ALL_UP";
  }
};

// A hard ceiling on ALL ArduinoJson allocations, including filter documents.
// Allocation headers are aligned, and failed realloc preserves the old block.
class JsonBudget : public ArduinoJson::Allocator {
 public:
  void *allocate(size_t size) override {
    if (size > KUMA_JSON_BUDGET - used_) return nullptr;
    auto *block = static_cast<Block *>(std::malloc(sizeof(Block) + size));
    if (!block) return nullptr;
    block->size = size;
    used_ += size;
    peak_ = std::max(peak_, used_);
    return block + 1;
  }
  void deallocate(void *pointer) override {
    if (!pointer) return;
    auto *block = static_cast<Block *>(pointer) - 1;
    used_ -= block->size;
    std::free(block);
  }
  void *reallocate(void *pointer, size_t size) override {
    if (!pointer) return allocate(size);
    if (!size) { deallocate(pointer); return nullptr; }
    auto *block = static_cast<Block *>(pointer) - 1;
    const size_t old_size = block->size;
    if (size > KUMA_JSON_BUDGET - (used_ - old_size)) return nullptr;
    auto *replacement = static_cast<Block *>(std::realloc(block, sizeof(Block) + size));
    if (!replacement) return nullptr;
    replacement->size = size;
    used_ = used_ - old_size + size;
    peak_ = std::max(peak_, used_);
    return replacement + 1;
  }
  size_t peak() const { return peak_; }

 private:
  struct alignas(std::max_align_t) Block { size_t size; };
  size_t used_{0}, peak_{0};
};

inline bool monitor_id(const char *text, uint32_t &id) {
  if (!text || !*text || *text == '0') return false;
  uint32_t value = 0;
  for (const char *p = text; *p; ++p) {
    if (*p < '0' || *p > '9') return false;
    const uint32_t digit = *p - '0';
    if (value > (std::numeric_limits<uint32_t>::max() - digit) / 10) return false;
    value = value * 10 + digit;
  }
  id = value;
  return true;
}

// Kuma uses UTC SQL timestamps. Also accept the equivalent ISO T / Z spelling
// and up to nine fractional digits. Canonical keys compare chronologically.
inline bool time_key(const char *text, char (&key)[30]) {
  if (!text || std::strlen(text) < 19) return false;
  for (size_t i = 0; i < 19; ++i) {
    const char c = text[i];
    if (i == 4 || i == 7) { if (c != '-') return false; }
    else if (i == 10) { if (c != ' ' && c != 'T') return false; }
    else if (i == 13 || i == 16) { if (c != ':') return false; }
    else if (c < '0' || c > '9') return false;
    key[i] = i == 10 ? ' ' : c;
  }
  auto two = [&](size_t i) { return (text[i] - '0') * 10 + text[i + 1] - '0'; };
  int year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 + two(2);
  int month = two(5), day = two(8);
  static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (year < 1970 || month < 1 || month > 12 || day < 1 ||
      day > days[month - 1] + (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ||
      two(11) > 23 || two(14) > 59 || two(17) > 59) return false;
  key[19] = '.';
  std::memset(key + 20, '0', 9);
  key[29] = '\0';
  size_t i = 19, fraction = 0;
  if (text[i] == '.') {
    ++i;
    while (text[i] >= '0' && text[i] <= '9') {
      if (fraction == 9) return false;
      key[20 + fraction++] = text[i++];
    }
    if (!fraction) return false;
  }
  if (text[i] == 'Z') ++i;
  return text[i] == '\0';
}

// Reader supplies peek(), read(), readBytes(). Values use ArduinoJson's bounded,
// filtered parser. Only the enclosing heartbeat objects/arrays are framed here.
template<class Reader> class JsonCursor {
 public:
  JsonCursor(Reader &reader, const char *&error) : reader_(reader), error_(error) {}
  void whitespace() { while (reader_.peek() == ' ' || reader_.peek() == '\r' || reader_.peek() == '\n' || reader_.peek() == '\t') reader_.read(); }
  bool take(char c) { whitespace(); if (reader_.peek() != c) return false; reader_.read(); return true; }
  bool expect(char c) { if (take(c)) return true; error_ = "JSON delimiter missing"; return false; }
  bool key(char (&out)[64], JsonBudget &budget) {
    whitespace();
    if (reader_.peek() != '"') { error_ = "JSON object key must be quoted"; return false; }
    char encoded[128]{};
    size_t used = 0;
    bool escaped = false;
    do {
      int c = reader_.read();
      if (c < 0 || used == sizeof(encoded) - 1) { error_ = "JSON key incomplete or too long"; return false; }
      encoded[used++] = static_cast<char>(c);
      if (used > 1 && c == '"' && !escaped) break;
      if (c == '\\' && !escaped) escaped = true; else escaped = false;
    } while (true);
    ArduinoJson::JsonDocument doc(&budget);
    auto result = ArduinoJson::deserializeJson(doc, encoded, used);
    const char *value = doc.template as<const char *>();
    if (result || !value || std::strlen(value) >= sizeof(out)) { error_ = "Invalid JSON key"; return false; }
    std::strcpy(out, value);
    return expect(':');
  }
  bool skip(JsonBudget &budget) {
    ArduinoJson::JsonDocument doc(&budget), filter(&budget);
    filter.set(false);
    whitespace();
    // A stream deserializer may read a number's following delimiter as its
    // lookahead. Isolate scalar tokens so our enclosing frame keeps that byte.
    ArduinoJson::DeserializationError result;
    int first = reader_.peek();
    if (first != '{' && first != '[' && first != '"') {
      char token[64]{};
      size_t size = 0;
      while (reader_.peek() >= 0 && reader_.peek() != ',' && reader_.peek() != '}' && reader_.peek() != ']' &&
             reader_.peek() != ' ' && reader_.peek() != '\n' && reader_.peek() != '\r' && reader_.peek() != '\t') {
        if (size == sizeof(token) - 1) { error_ = "Ignored scalar exceeds token limit"; return false; }
        token[size++] = static_cast<char>(reader_.read());
      }
      result = ArduinoJson::deserializeJson(doc, token, size, ArduinoJson::DeserializationOption::Filter(filter));
    } else {
      result = ArduinoJson::deserializeJson(doc, reader_, ArduinoJson::DeserializationOption::Filter(filter),
                                           ArduinoJson::DeserializationOption::NestingLimit(12));
    }
    if (!result) return true;
    error_ = result.c_str(); return false;
  }
  bool finish() { whitespace(); if (reader_.peek() < 0) return true; error_ = "Trailing JSON data"; return false; }
 private:
  Reader &reader_;
  const char *&error_;
};

template<class Reader>
bool parse_metadata(Reader &reader, ServiceCache &cache, const char *&error, size_t &peak) {
  JsonBudget budget;
  ArduinoJson::JsonDocument filter(&budget), doc(&budget);
  filter["publicGroupList"][0]["monitorList"][0]["id"] = true;
  filter["publicGroupList"][0]["monitorList"][0]["name"] = true;
  auto result = ArduinoJson::deserializeJson(doc, reader, ArduinoJson::DeserializationOption::Filter(filter),
                                            ArduinoJson::DeserializationOption::NestingLimit(12));
  peak = budget.peak();
  if (result) { error = result.c_str(); return false; }
  JsonCursor<Reader> cursor(reader, error);
  if (!cursor.finish()) return false;
  if (!doc["publicGroupList"].template is<ArduinoJson::JsonArray>()) { error = "Missing publicGroupList array"; return false; }
  ServiceCache next;
  next.had_success = cache.had_success;
  next.stale = cache.stale;
  const ArduinoJson::JsonArray groups = doc["publicGroupList"].template as<ArduinoJson::JsonArray>();
  for (ArduinoJson::JsonObject group : groups) {
    if (!group["monitorList"].is<ArduinoJson::JsonArray>()) { error = "Missing monitorList array"; return false; }
    const ArduinoJson::JsonArray monitors = group["monitorList"].as<ArduinoJson::JsonArray>();
    for (ArduinoJson::JsonObject item : monitors) {
      if (!item["id"].is<uint32_t>() || item["id"].as<uint32_t>() == 0) { error = "Missing/invalid monitor ID"; return false; }
      uint32_t id = item["id"].as<uint32_t>();
      const char *name = item["name"].as<const char *>();
      if (!name || !*name || std::strlen(name) > KUMA_NAME_BYTES) { error = "Missing/overlong monitor name"; return false; }
      if (next.find(id) >= 0) { error = "Duplicate monitor ID"; return false; }
      if (next.count == KUMA_MAX_MONITORS) { error = "Monitor capacity exceeded"; return false; }
      Monitor &target = next.monitors[next.count++];
      int old = cache.find(id);
      if (old >= 0) target = cache.monitors[old];
      target.id = id;
      std::strcpy(target.name, name);
      for (char *p = target.name; *p; ++p) if (static_cast<unsigned char>(*p) < 32 || *p == 127) *p = ' ';
    }
  }
  next.metadata_valid = true;
  cache = next;  // Commit only after the entire response passes validation.
  return true;
}

template<class Reader>
bool parse_heartbeats(Reader &reader, ServiceCache &cache, const char *&error, size_t &peak,
                      void (*yield_fn)() = nullptr) {
  JsonBudget budget;
  ArduinoJson::JsonDocument filter(&budget), doc(&budget);
  filter["status"] = true;
  filter["time"] = true;
  JsonCursor<Reader> cursor(reader, error);
  ServiceCache next = cache;
  for (size_t i = 0; i < next.count; ++i) { next.monitors[i].status = ServiceStatus::UNKNOWN; next.monitors[i].heartbeat[0] = '\0'; }
  bool found = false, seen[KUMA_MAX_MONITORS]{};
  size_t beat_count = 0;
  if (!cursor.expect('{')) return false;
  if (!cursor.take('}')) { do {
    char key[64];
    if (!cursor.key(key, budget)) return false;
    if (std::strcmp(key, "heartbeatList") != 0) {
      if (!cursor.skip(budget)) return false;
    } else {
      if (found) { error = "Duplicate heartbeatList"; return false; }
      found = true;
      if (!cursor.expect('{')) return false;
      if (!cursor.take('}')) { do {
        if (!cursor.key(key, budget)) return false;
        uint32_t id;
        if (!monitor_id(key, id)) { error = "Invalid heartbeat monitor ID"; return false; }
        int index = next.find(id);
        if (index < 0) {
          if (!cursor.skip(budget)) return false;
        } else {
          if (seen[index]) { error = "Duplicate heartbeat monitor ID"; return false; }
          seen[index] = true;
          if (!cursor.expect('[')) return false;
          char newest[30]{};
          if (!cursor.take(']')) do {
            doc.clear();
            auto result = ArduinoJson::deserializeJson(doc, reader, ArduinoJson::DeserializationOption::Filter(filter),
                                                      ArduinoJson::DeserializationOption::NestingLimit(12));
            peak = std::max(peak, budget.peak());
            if (result) { error = result.c_str(); return false; }
            if (!doc.template is<ArduinoJson::JsonObject>()) { error = "Heartbeat must be an object"; return false; }
            const char *time = doc["time"].template as<const char *>();
            char candidate[30];
            if (!time_key(time, candidate)) { error = "Missing/invalid heartbeat UTC time"; return false; }
            if (std::strcmp(candidate, newest) >= 0) {
              std::strcpy(newest, candidate);
              std::strcpy(next.monitors[index].heartbeat, time);
              int status = doc["status"].template is<int>() ? doc["status"].template as<int>() : -1;
              next.monitors[index].status = status >= 0 && status <= 3 ? static_cast<ServiceStatus>(status) : ServiceStatus::UNKNOWN;
            }
            if (++beat_count % 32 == 0 && yield_fn) yield_fn();
          } while (cursor.take(','));
          if (newest[0] && !cursor.expect(']')) return false;
        }
      } while (cursor.take(','));
      if (!cursor.expect('}')) return false;
      }
    }
  } while (cursor.take(','));
  if (!cursor.expect('}')) return false;
  }
  if (!cursor.finish()) return false;
  if (!found) { error = "Missing heartbeatList"; return false; }
  peak = std::max(peak, budget.peak());
  cache = next;
  return true;
}

}  // namespace pocket_monitor
