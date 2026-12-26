#include "kuma_parser.h"
#include "kuma_reader.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace pocket_monitor;

struct FakeTransport {
  std::string data;
  size_t offset{0}, fragment{7};
  bool connected{true}, premature_eof{false}, already_received{false};
  uint32_t clock_ms{0}, per_read_ms{0};
  int read(char *out, size_t count) {
    clock_ms += per_read_ms;
    size_t n = std::min({count, fragment, data.size() - offset});
    std::memcpy(out, data.data() + offset, n);
    offset += n;
    return static_cast<int>(n);
  }
  bool complete() const { return !premature_eof && (already_received || offset == data.size()); }
  bool ready() const { return connected; }
  uint32_t elapsed_ms() const { return clock_ms; }
};

static unsigned checks = 0;
static void require(bool ok, const char *message) {
  ++checks;
  if (!ok) throw std::runtime_error(message);
}

int main() {
  try {
    const std::string body = "{\"heartbeatList\":{}}";
    for (size_t fragment : {size_t(1), size_t(7), size_t(512)}) {
      FakeTransport transport{body};
      transport.fragment = fragment;
      transport.already_received = true;  // IDF can buffer a whole small body during headers.
      HttpBodyReader<FakeTransport> reader(transport, body.size());
      ServiceCache cache;
      const char *error = nullptr;
      size_t peak = 0;
      require(parse_heartbeats(reader, cache, error, peak), "Fragmented/buffered body failed");
      require(reader.transfer_complete(body.size(), false), "Complete Content-Length body rejected");
      require(reader.bytes() == body.size(), "Buffered body was skipped");
      require(reader.transfer_complete(-1, true), "Completed chunked body rejected");
      require(!reader.transfer_complete(body.size() + 1, false), "Wrong Content-Length accepted");
    }
    {
      FakeTransport transport{"{broken}"};
      HttpBodyReader<FakeTransport> reader(transport, 1024);
      ServiceCache cache;
      const char *error = nullptr;
      size_t peak = 0;
      bool parsed = parse_heartbeats(reader, cache, error, peak);
      require(!parsed && error, "Malformed JSON did not produce a parser error");
      require(reader.validation_error(parsed, error, transport.data.size(), false) == error,
              "Parser error was mislabeled as an incomplete HTTP transfer");
    }
    {
      FakeTransport transport{body};
      transport.premature_eof = true;  // JSON ends cleanly, HTTP framing does not.
      HttpBodyReader<FakeTransport> reader(transport, 1024);
      ServiceCache cache;
      const char *error = nullptr;
      size_t peak = 0;
      parse_heartbeats(reader, cache, error, peak);
      require(reader.error(), "Missing HTTP terminator not diagnosed");
      require(!reader.transfer_complete(-1, true), "Truncated chunk framing was accepted");
    }
    {
      FakeTransport transport{body + std::string(2048, ' ')};
      HttpBodyReader<FakeTransport> reader(transport, 64);
      ServiceCache cache;
      const char *error = nullptr;
      size_t peak = 0;
      parse_heartbeats(reader, cache, error, peak);
      require(reader.error() && !reader.transfer_complete(-1, true), "Oversize response was silently parsed");
    }
    {
      FakeTransport transport{body};
      transport.connected = false;
      HttpBodyReader<FakeTransport> reader(transport, 1024);
      require(reader.read() == -1 && reader.error(), "Connectivity loss did not cancel reading");
      require(transport.offset == 0, "Read started while offline");
    }
    {
      FakeTransport transport{body};
      transport.clock_ms = KUMA_CONNECT_TIMEOUT_MS;
      HttpBodyReader<FakeTransport> reader(transport, 1024);
      ServiceCache cache;
      const char *error = nullptr;
      size_t peak = 0;
      require(parse_heartbeats(reader, cache, error, peak), "A 5-second connection exhausted the body deadline");
      require(reader.transfer_complete(body.size(), false), "Response after slow connect was rejected");
    }
    {
      FakeTransport transport{body};
      transport.clock_ms = KUMA_DEADLINE_MS;
      HttpBodyReader<FakeTransport> reader(transport, 1024);
      require(reader.read() == -1 && reader.error(), "Expired deadline was ignored");
    }
    {
      FakeTransport transport{body};
      transport.per_read_ms = KUMA_DEADLINE_MS / 2;
      HttpBodyReader<FakeTransport> reader(transport, 1024);
      ServiceCache cache;
      const char *error = nullptr;
      size_t peak = 0;
      parse_heartbeats(reader, cache, error, peak);
      require(reader.error() && !reader.transfer_complete(-1, true), "Slow transfer exceeded total deadline");
    }
    std::cout << "PASS: " << checks << " bounded HTTP reader checks (ASan/UBSan).\n";
  } catch (const std::exception &error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
