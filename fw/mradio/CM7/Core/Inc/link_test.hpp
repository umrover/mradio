#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "config.hpp"
#include "radio.hpp"

namespace mrover::link_test {

struct Config {
    config::Link link = config::Link::halow;
    const Radio *radio = nullptr;
    std::string_view local_ip;
    std::string_view peer_ip;
    bool is_ap = false;
    bool flood = false;
    // 0 floods as fast as the link takes it
    uint32_t flood_rate_kbps = 0;
};

// receives the peer's flood on one link, prints a report every 5 s and floods if configured
[[nodiscard]] bool init(const Config &config);

// wifi heartbeats come from its monitor, since mmping runs one session and halow windows hold it
void record_ping(config::Link link, std::optional<uint32_t> rtt_ms);

} // namespace mrover::link_test
