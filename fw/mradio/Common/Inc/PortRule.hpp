#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "PacketInfo.hpp"
#include "TunnelLinks.hpp"

namespace mrover {
struct PortRule {
    PacketPriority priority = PacketPriority::LOW;
    TunnelLink link = TunnelLink::halow;
    std::uint16_t port_begin = 0;
    std::uint16_t port_end = 0;
};

constexpr std::size_t MAX_PORT_RULES = 16;

struct PortRuleSet {
    std::uint32_t count{0};
    std::array<PortRule, MAX_PORT_RULES> rules{};
};

// a write first writes to the inactive set then switches it to active
struct PortRuleTable {
    std::atomic<std::uint32_t> active{0};
    std::array<PortRuleSet, 2> sets{};
};

// struct for grouping and routing
struct ClassifiedFrame {
    PacketPriority priority = PacketPriority::HIGH;
    TunnelLink link = TunnelLink::halow;
    bool is_udp = false; // for CM4 to never group TCP traffic
};

// frame must hold a full Ethernet header, callers drop anything shorter
ClassifiedFrame classify_frame(const std::uint8_t *frame, std::uint16_t len);

// updates shared in memory struct as well as writes through to flash
void set_port_rules(const PortRule *rules, std::size_t count);

} // namespace mrover
