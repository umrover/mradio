#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "links.hpp"

namespace mrover::link_status {

struct TxStats {
    std::optional<std::uint8_t> mcs;
    std::optional<std::uint64_t> packets;
    std::optional<std::uint64_t> failed;
    // HaLow only, since boot
    std::optional<std::uint32_t> status_gap_max_ms;
    std::optional<std::uint32_t> status_stalls;
};

// total stats of a link since boot
class RunningTotal {
public:
    std::uint64_t add(std::uint32_t count) {
        m_total += count >= m_last ? count - m_last : count;
        m_last = count;
        return m_total;
    }

private:
    std::uint32_t m_last = 0;
    std::uint64_t m_total = 0;
};

enum class State { down, associating, up };

struct Status {
    State state = State::down;
    std::uint32_t changed_ms = 0;
    std::optional<std::uint32_t> rtt_ms;
    std::uint32_t heartbeats_sent = 0;
    std::uint32_t heartbeats_acked = 0;
    std::optional<std::int32_t> rssi_dbm;
    std::optional<std::int32_t> noise_dbm;
    std::uint64_t tx_bytes = 0;
    std::uint64_t rx_bytes = 0;
    TxStats tx;
};

void set_active(Link link, bool active);
void set_up(Link link, bool up);
void record_heartbeats(Link link, std::uint32_t sent, std::uint32_t acked,
                       std::optional<std::uint32_t> rtt_ms);
void set_signal(Link link, std::optional<std::int32_t> rssi_dbm,
                std::optional<std::int32_t> noise_dbm);
void set_tx_stats(Link link, const TxStats &tx);
Status get_snapshot(Link link);

// points netif to our callback functions so we get stats
void tap_netif(Link link, std::string_view local_ip);

} // namespace mrover::link_status
