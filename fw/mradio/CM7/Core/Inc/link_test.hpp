#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "links.hpp"
#include "radio.hpp"

namespace mrover::link_test {

struct Config {
    Link link = Link::halow;
    const Radio *radio = nullptr;
    std::string_view local_ip;
    std::string_view peer_ip;
    bool is_ap = false;
    bool flood = false;
    // 0 floods as fast as the link takes it
    uint32_t flood_rate_kbps = 0;
};

// receives the peer's flood on one link, prints a report every second and floods if configured
// the base also relays each report to the rover, which prints it with a peer prefix
[[nodiscard]] bool init(const Config &config);

// wifi heartbeats come from its monitor, since mmping runs one session and halow windows hold it
void record_ping(Link link, std::optional<uint32_t> rtt_ms);

// a one ping window restarts with the same counts, so the monitor needs this to see a new one, odd mid restart
uint32_t ping_sessions();

} // namespace mrover::link_test
