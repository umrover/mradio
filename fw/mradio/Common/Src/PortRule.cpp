#include "PortRule.hpp"

#include <algorithm>
#include <atomic>

#include "CriticalSection.hpp"
#include "EthBridge.hpp"

namespace mrover {

void set_port_rules(const PortRule *rules, std::size_t count) {
    const std::uint32_t next = shared.port_rules.active.load() == 0 ? 1 : 0;
    PortRuleSet &set = shared.port_rules.sets[next];
    set.count = static_cast<std::uint32_t>(std::min(count, MAX_PORT_RULES));
    std::copy_n(rules, set.count, set.rules.begin());
    shared.port_rules.active.store(next, std::memory_order_release);
}

namespace {

constexpr ClassifiedFrame NOT_UDP{
    .priority = PacketPriority::HIGH, .link = TunnelLink::halow, .is_udp = false};
constexpr ClassifiedFrame UNMATCHED_UDP{
    .priority = PacketPriority::LOW, .link = TunnelLink::wifi, .is_udp = true};

std::uint16_t read_u16(const std::uint8_t *bytes) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[0]) << 8) | bytes[1]);
}

ClassifiedFrame classify_port(std::uint16_t dst_port) {
    ClassifiedFrame classified = UNMATCHED_UDP;
    const CriticalSection section;
    const PortRuleSet &set =
        shared.port_rules.sets[shared.port_rules.active.load(std::memory_order_acquire) & 1U];
    const std::uint32_t count = std::min<std::uint32_t>(set.count, MAX_PORT_RULES);
    for (std::size_t i = 0; i < count; ++i) {
        const PortRule &rule = set.rules[i];
        if (dst_port >= rule.port_begin && dst_port <= rule.port_end) {
            classified.priority = std::max(classified.priority, rule.priority);
            classified.link = std::min(classified.link, rule.link);
        }
    }
    return classified;
}

} // namespace

FrameClassifier::FragmentedDatagram *FrameClassifier::find(const DatagramKey &key) {
    for (FragmentedDatagram &datagram : m_datagrams) {
        if (datagram.used && datagram.key == key) {
            return &datagram;
        }
    }
    return nullptr;
}

void FrameClassifier::remember(const DatagramKey &key, const ClassifiedFrame &classified) {
    FragmentedDatagram *datagram = find(key);
    if (datagram == nullptr) {
        datagram = &m_datagrams[m_next];
        m_next = (m_next + 1) % m_datagrams.size();
    }
    *datagram = {.key = key, .classified = classified, .used = true};
}

ClassifiedFrame FrameClassifier::classify(const std::uint8_t *frame, std::uint16_t len) {
    // non ipv4 packets, such as ARP
    if (len < 34 || frame[12] != 0x08 || frame[13] != 0x00) {
        return NOT_UDP;
    }

    const std::uint8_t ver_ihl = frame[14];
    const std::uint16_t ihl_bytes = static_cast<std::uint16_t>((ver_ihl & 0x0FU) * 4U);
    const std::uint8_t ip_proto = frame[23];

    // tcp, icmp, non-udp ipv4, or a malformed header
    if ((ver_ihl >> 4) != 4 || ihl_bytes < 20 || ip_proto != 17) {
        return NOT_UDP;
    }

    const std::uint16_t frag_field = read_u16(frame + 20);
    const bool more_fragments = (frag_field & 0x2000U) != 0;
    DatagramKey key{};
    std::copy_n(frame + 18, 2, key.begin());
    std::copy_n(frame + 26, 8, key.begin() + 2);

    if ((frag_field & 0x1FFFU) != 0) {
        const FragmentedDatagram *const datagram = find(key);
        return datagram != nullptr ? datagram->classified : UNMATCHED_UDP;
    }
    if (len < 14U + ihl_bytes + 8U) {
        return NOT_UDP;
    }

    const ClassifiedFrame classified = classify_port(read_u16(frame + 14U + ihl_bytes + 2U));
    if (more_fragments) {
        remember(key, classified);
    }
    return classified;
}
} // namespace mrover
