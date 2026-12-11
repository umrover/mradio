#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace mrover {

// access point or station
enum class RadioRole : uint8_t { ap, sta };

struct RadioConfig {
    RadioRole role = RadioRole::sta;
    std::string_view ssid;
    std::string_view passphrase;
    std::string_view local_ip;
    std::string_view netmask = "255.255.255.0";
    std::string_view gateway;
};

struct RadioSignal {
    std::optional<int32_t> rssi_dbm;
    std::optional<int32_t> noise_dbm;
};

} // namespace mrover
