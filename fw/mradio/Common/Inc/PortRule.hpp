#pragma once
#include <atomic>
#include <array>

#include "tunnel_links.hpp"
#include "PacketInfo.hpp"

namespace mrover {
    struct PortRule {
        PacketPriority priority = PacketPriority::LOW;
        TunnelLink link = TunnelLink::halow;
        std::uint16_t port_begin = 0;
        std::uint16_t port_end = 0;
    };

    // a full list must fit in one POST request
    constexpr std::size_t MAX_PORT_RULES = 16;
        
    // table for holding port priority rules
    struct PortRuleTable {
        std::atomic<std::uint32_t> seq{0};
        std::uint32_t count{0};
        std::array<PortRule, MAX_PORT_RULES> rules{};
    };

    // struct for classifying packets for grouping and routing
    struct ClassifiedFrame {
        PacketPriority priority = PacketPriority::HIGH;
        TunnelLink link = TunnelLink::halow;
        bool is_udp = false;
    };

    // class for storing local copy of port priority rules
    class PortRuleCache {
    private:
        std::uint32_t m_seq{0};
        std::uint32_t m_count{0};
        std::array<PortRule, MAX_PORT_RULES> m_rules{};

        void sync();

    public:
        ClassifiedFrame classify(const std::uint8_t *frame, std::uint16_t len);
    };

} // namespace mrover
