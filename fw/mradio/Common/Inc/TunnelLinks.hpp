#pragma once
#include <cstddef>
#include <cstdint>

namespace mrover {

enum class TunnelLink : std::uint8_t { halow, wifi };

constexpr std::size_t NUM_TUNNEL_LINKS = 2;

} // namespace mrover
