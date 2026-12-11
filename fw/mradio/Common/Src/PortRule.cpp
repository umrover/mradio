#include "PortRule.hpp"

#include <algorithm>
#include <atomic>

#include "CriticalSection.hpp"
#include "EthBridge.hpp"

namespace mrover {

void set_port_rules(const PortRule *rules, std::size_t count) {
    const std::uint32_t next = (shared.port_rules.active.load(std::memory_order_relaxed) & 1U) ^ 1U;
    PortRuleSet &set = shared.port_rules.sets[next];
    set.count = static_cast<std::uint32_t>(std::min(count, MAX_PORT_RULES));
    std::copy_n(rules, set.count, set.rules.begin());
    shared.port_rules.active.store(next, std::memory_order_release);
}

// classifies a packet's priority and if it is a udp packet
// expects frame to be valid
ClassifiedFrame classify_frame(const std::uint8_t *frame, std::uint16_t len) {
    // non ipv4 packets, such as ARP
    if (len < 34 || frame[12] != 0x08 || frame[13] != 0x00) {
        return {.priority = PacketPriority::HIGH, .link = TunnelLink::halow, .is_udp = false};
    }

    const std::uint8_t ver_ihl = frame[14];
    const std::uint16_t ihl_bytes = static_cast<std::uint16_t>(ver_ihl & 0x0FU) * 4U;
    const std::uint16_t frag_field =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(frame[20]) << 8) | frame[21]);
    const std::uint8_t ip_proto = frame[23];

    // tcp, icmp, non-udp ipv4, fragment, or a malformed header
    if ((ver_ihl >> 4) != 4 || ihl_bytes < 20 || ip_proto != 17 || (frag_field & 0x1FFFU) != 0 ||
        len < 14U + ihl_bytes + 8U) {
        return {.priority = PacketPriority::HIGH, .link = TunnelLink::halow, .is_udp = false};
    }

    // udp
    const std::uint16_t dst_port =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(frame[14U + ihl_bytes + 2U]) << 8) |
                                   frame[14U + ihl_bytes + 3U]);
    PacketPriority best = PacketPriority::LOW;
    TunnelLink link = TunnelLink::wifi;
    {
        const CriticalSection section;
        const PortRuleSet &set =
            shared.port_rules.sets[shared.port_rules.active.load(std::memory_order_acquire) & 1U];
        const std::uint32_t count = std::min<std::uint32_t>(set.count, MAX_PORT_RULES);
        for (std::size_t i = 0; i < count; ++i) {
            const PortRule &rule = set.rules[i];
            if (dst_port >= rule.port_begin && dst_port <= rule.port_end) {
                best = std::max(best, rule.priority);
                link = std::min(link, rule.link);
            }
        }
    }

    return {.priority = best, .link = link, .is_udp = true};
}
} // namespace mrover
