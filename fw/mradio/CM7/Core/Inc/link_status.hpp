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
};

// turns a driver counter that restarts at zero into a total since boot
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

struct Snapshot {
    bool active = false; // the radio runs and is trying to link
    bool up =
        false; // TODO: why separate from active A: this var and active make up the three states of
               // a link: down, associating (which is active = true, up = false) and up -kevin
    std::uint32_t changed_ms = 0; // TODO: We probably don't need this lowk A: nice to have though?
                                  // since if you want to know when a link went down, how long ago
                                  // it was. i think it was useful at last testing session -kevin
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
Snapshot snapshot(Link link);
std::string_view state_name(const Snapshot &link);

// call again whenever the driver may have recreated the netif
void count_traffic(Link link, std::string_view local_ip);

} // namespace mrover::link_status
