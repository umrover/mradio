#pragma once

#include <cstddef>
#include <cstdint>
#include "tunnel_links.hpp"

namespace mrover {

enum class Link : std::uint8_t { halow, wifi_2_4, wifi_5 };

enum class WifiBand : std::uint8_t { ghz2_4, ghz5 };

constexpr Link wifi_link(WifiBand band) {
    return band == WifiBand::ghz2_4 ? Link::wifi_2_4 : Link::wifi_5;
}

// competition sub-bands: 902 to 910, 911 to 919, 920 to 928 MHz
enum class SubBand : std::uint8_t { low, mid, high };

} // namespace mrover
