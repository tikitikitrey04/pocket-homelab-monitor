#pragma once

#include <cstddef>
#include <cstdint>
#include "kuma_timing.h"

namespace pocket_monitor {

// Transport reads decoded HTTP body bytes, exposes transfer completion, and
// reports readiness/deadline time. The same bounded reader is tested on the Mac.
template<class Transport> class HttpBodyReader {
 public:
  HttpBodyReader(Transport &transport, size_t limit) : transport_(transport), limit_(limit) {}
  int peek() { if (position_ == available_ && !fill_()) return -1; return buffer_[position_]; }
  int read() { int value = peek(); if (value >= 0) ++position_; return value; }
  size_t readBytes(char *target, size_t count) {
    size_t n = 0;
    for (; n < count; ++n) { int value = read(); if (value < 0) break; target[n] = static_cast<char>(value); }
    return n;
  }
  const char *error() const { return error_; }
  size_t bytes() const { return received_; }
  bool transfer_complete(int64_t expected_length, bool chunked) const {
    return finished_ && !error_ && transport_.complete() &&
           (chunked || expected_length < 0 || received_ == static_cast<size_t>(expected_length));
  }
  const char *validation_error(bool parsed, const char *parse_error, int64_t expected_length, bool chunked) const {
    if (error_) return error_;
    // A parser can stop early on bad JSON without consuming the remaining HTTP
    // bytes. Preserve that diagnosis rather than falsely reporting truncation.
    if (!parsed) return parse_error ? parse_error : "JSON parsing failed";
    if (!transfer_complete(expected_length, chunked)) return "HTTP transfer incomplete; JSON result rejected";
    return nullptr;
  }

 private:
  bool fill_() {
    if (finished_ || error_) return false;
    if (!transport_.ready()) { error_ = "Wi-Fi/VPN connectivity lost"; return false; }
    if (transport_.elapsed_ms() >= KUMA_DEADLINE_MS) { error_ = "HTTP request deadline exceeded"; return false; }
    // Complete transfers can still have unread bytes buffered during headers.
    // Always drain read() before accepting EOF.
    int n = transport_.read(reinterpret_cast<char *>(buffer_), sizeof(buffer_));
    if (n <= 0) {
      if (n == 0 && transport_.complete()) finished_ = true;
      else error_ = "HTTP read failed, timed out, or transfer truncated";
      return false;
    }
    received_ += static_cast<size_t>(n);
    if (received_ > limit_) { error_ = "HTTP body exceeds configured byte limit"; return false; }
    position_ = 0;
    available_ = static_cast<size_t>(n);
    return true;
  }
  Transport &transport_;
  size_t limit_, position_{0}, available_{0}, received_{0};
  uint8_t buffer_[512]{};
  const char *error_{nullptr};
  bool finished_{false};
};

}  // namespace pocket_monitor
