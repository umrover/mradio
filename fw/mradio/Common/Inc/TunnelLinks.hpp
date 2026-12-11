#pragma once
#include <cstdint>

namespace mrover {

enum class TunnelLink : std::uint8_t { halow, wifi };
inline constexpr std::size_t LINK_COUNT = 3;

} // namespace mrover
