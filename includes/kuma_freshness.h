#pragma once

#include "kuma_parser.h"
#include <cstdint>
#include <cstring>

namespace pocket_monitor {

// Acquisition state is independent of the service's UP/DOWN/etc. health.
enum class FreshnessState : uint8_t {
  LIVE, UNKNOWN, WIFI_DISCONNECTED, VPN_DISCONNECTED, KUMA_UNREACHABLE, INVALID_RESPONSE
};
inline const char *freshness_name(FreshnessState state) {
  static const char *const names[] = {
      "LIVE", "UNKNOWN", "WIFI_DISCONNECTED", "VPN_DISCONNECTED", "KUMA_UNREACHABLE", "INVALID_RESPONSE"};
  return names[static_cast<unsigned>(state)];
}

enum class PollFailure : uint8_t { NONE, UNREACHABLE, INVALID_RESPONSE, LOCAL_FAULT };

inline PollFailure http_failure(int status) {
  if (status == 200) return PollFailure::NONE;
  return status >= 500 && status <= 599 ? PollFailure::UNREACHABLE : PollFailure::INVALID_RESPONSE;
}
inline PollFailure body_failure(bool parsed, bool reader_failed, bool oversized, bool transfer_complete) {
  if (oversized) return PollFailure::INVALID_RESPONSE;
  if (reader_failed) return PollFailure::UNREACHABLE;
  return parsed && transfer_complete ? PollFailure::NONE : PollFailure::INVALID_RESPONSE;
}

struct PollCycle {
  uint32_t generation{0};
  bool metadata_required{false}, metadata_ok{false}, heartbeat_ok{false};
  PollFailure metadata_failure{PollFailure::UNREACHABLE}, heartbeat_failure{PollFailure::UNREACHABLE};
  uint64_t completed_uptime_ms{0};
  int64_t completed_utc_epoch_s{0};  // Zero means the wall clock is not synchronized.
};

// Main-loop-owned published data. Failed/partial/old-generation cycles cannot
// change a service, its name/ID, heartbeat, or the last-success timestamps.
class SnapshotStore {
 public:
  bool observe_connectivity(bool wifi, bool vpn) {
    const bool changed = !connectivity_known_ || wifi != wifi_ || vpn != vpn_;
    if (!changed) return false;
    ++generation_;
    connectivity_known_ = true;
    wifi_ = wifi;
    vpn_ = vpn;
    if (!wifi_) state_ = FreshnessState::WIFI_DISCONNECTED;
    else if (!vpn_) state_ = FreshnessState::VPN_DISCONNECTED;
    else state_ = FreshnessState::UNKNOWN;  // Restored links still need a complete poll.
    snapshot_.failed();
    return true;
  }

  bool complete_cycle(const ServiceCache &candidate, const PollCycle &cycle) {
    if (!connected() || cycle.generation != generation_) return false;
    if (cycle.metadata_required && !cycle.metadata_ok) {
      fail(cycle.metadata_failure);
      return false;
    }
    if (!cycle.heartbeat_ok) {
      fail(cycle.heartbeat_failure);
      return false;
    }
    if (!candidate.metadata_valid) {
      fail(PollFailure::INVALID_RESPONSE);
      return false;
    }
    snapshot_ = candidate;
    snapshot_.succeeded();
    has_snapshot_ = true;
    last_success_ms_ = cycle.completed_uptime_ms;
    last_success_utc_s_ = cycle.completed_utc_epoch_s;
    state_ = FreshnessState::LIVE;
    return true;
  }

  void fail(PollFailure failure) {
    if (!wifi_) state_ = FreshnessState::WIFI_DISCONNECTED;
    else if (!vpn_) state_ = FreshnessState::VPN_DISCONNECTED;
    else if (failure == PollFailure::INVALID_RESPONSE) state_ = FreshnessState::INVALID_RESPONSE;
    else if (failure == PollFailure::UNREACHABLE) state_ = FreshnessState::KUMA_UNREACHABLE;
    else state_ = FreshnessState::UNKNOWN;
    snapshot_.failed();
  }
  void local_fault() {
    if (connected()) state_ = FreshnessState::UNKNOWN;
    snapshot_.failed();
  }

  const ServiceCache &snapshot() const { return snapshot_; }
  FreshnessState state() const { return state_; }
  bool has_snapshot() const { return has_snapshot_; }
  bool live() const { return has_snapshot_ && state_ == FreshnessState::LIVE; }
  bool stale() const { return !live(); }
  bool connected() const { return wifi_ && vpn_; }
  uint32_t generation() const { return generation_; }
  uint64_t last_success_uptime_ms() const { return last_success_ms_; }
  int64_t last_success_utc_epoch_s() const { return last_success_utc_s_; }
  uint64_t age_ms(uint64_t now) const {
    return has_snapshot_ && now >= last_success_ms_ ? now - last_success_ms_ : 0;
  }

 private:
  ServiceCache snapshot_;
  uint64_t last_success_ms_{0};
  int64_t last_success_utc_s_{0};
  uint32_t generation_{0};
  FreshnessState state_{FreshnessState::UNKNOWN};
  bool has_snapshot_{false}, connectivity_known_{false}, wifi_{false}, vpn_{false};
};

// Cache only IDs/names separately. A good catalog survives a heartbeat failure
// without publishing a partial snapshot or retaining a second heartbeat history.
class MonitorCatalog {
 public:
  void update(const ServiceCache &parsed) {
    count_ = parsed.count;
    valid_ = parsed.metadata_valid;
    for (size_t i = 0; i < count_; ++i) {
      entries_[i].id = parsed.monitors[i].id;
      std::strcpy(entries_[i].name, parsed.monitors[i].name);
    }
  }
  void prepare(ServiceCache &staging, const ServiceCache &published) const {
    staging.count = count_;
    staging.metadata_valid = valid_;
    staging.stale = true;
    staging.had_success = published.had_success;
    for (size_t i = 0; i < count_; ++i) {
      Monitor monitor;
      int old = published.find(entries_[i].id);
      if (old >= 0) monitor = published.monitors[old];
      monitor.id = entries_[i].id;
      std::strcpy(monitor.name, entries_[i].name);
      staging.monitors[i] = monitor;
    }
  }
  bool valid() const { return valid_; }

 private:
  struct Entry { uint32_t id{0}; char name[KUMA_NAME_BYTES + 1]{}; };
  Entry entries_[KUMA_MAX_MONITORS]{};
  size_t count_{0};
  bool valid_{false};
};

}  // namespace pocket_monitor
