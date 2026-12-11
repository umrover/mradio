#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace mrover {

// Whether radio is an access point or station
enum class RadioRole : uint8_t { ap, sta };

// Radio config information, default radio role is station
struct RadioConfig {
    RadioRole role = RadioRole::sta;
    std::string_view ssid;
    std::string_view passphrase;
    std::string_view local_ip;
    std::string_view netmask = "255.255.255.0";
    std::string_view gateway;
};

// Signal indicator. rssi closer to 0 is better, more negative noise is better
struct RadioSignal {
    std::optional<int32_t> rssi_dbm;
    std::optional<int32_t> noise_dbm;
};

} // namespace mrover
