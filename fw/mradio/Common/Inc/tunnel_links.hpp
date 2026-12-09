#pragma once
#include <cstdint>

namespace mrover {
// the one link the Ethernet tunnel sends over, with no failover so a test measures that link
enum class TunnelLink : std::uint8_t { halow, wifi };
inline constexpr std::size_t LINK_COUNT = 3;

} // namespace mrover
