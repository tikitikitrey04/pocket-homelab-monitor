#pragma once
#include <cstdint>

namespace pocket_monitor {
constexpr uint32_t KUMA_CONNECT_TIMEOUT_MS = 5000;
constexpr uint32_t KUMA_IO_TIMEOUT_MS = 750;
// Includes connection establishment, headers and parsing. This must leave room
// for the diagnostic 5-second connect wait; the old 4-second budget did not.
constexpr uint32_t KUMA_DEADLINE_MS = 12000;
static_assert(KUMA_DEADLINE_MS > KUMA_CONNECT_TIMEOUT_MS + KUMA_IO_TIMEOUT_MS);
}  // namespace pocket_monitor
