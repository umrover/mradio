#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <variant>

#include "cmsis_os2.h"
#include "halow_bands.hpp"
#include "link_status.hpp"
#include "mmipal.h"
#include "mmwlan.h"
#include "radio.hpp"

namespace mrover {

struct HalowTuning {
    SubBand sub_band = SubBand::mid;
    halow::Bandwidth bandwidth = halow::Bandwidth::mhz8;
    uint16_t max_tx_power_dbm = 0;
    std::optional<uint8_t> mcs;

    bool operator==(const HalowTuning &) const = default;
};

class HalowRadio {
public:
    HalowRadio() = default;
    HalowRadio(const HalowRadio &) = delete;
    HalowRadio &operator=(const HalowRadio &) = delete;

    bool init(const RadioConfig &config, const HalowTuning &tuning);
    bool retune(const HalowTuning &tuning);
    bool rejoin(); // for the station to explicitly drop and reconnect
    HalowTuning tuning() const;
    bool is_on() const { return m_on; }
    bool is_peer_up() const { return m_peer_up; }
    RadioSignal signal() const;
    link_status::TxStats sample_tx_stats();

private:
    bool is_ap() const { return m_role == RadioRole::ap; }
    bool write_tuning(const HalowTuning &tuning); // call with link disabled
    bool start(const HalowTuning &tuning);
    static void ap_link_status_callback(const mmwlan_ap_sta_status *status, void *arg);
    static void sta_link_status_callback(const mmipal_link_status *status, void *arg);

    osMutexId_t m_mutex = nullptr;
    osMutexId_t m_tuning_mutex = nullptr; // acquire AFTER m_mutex
    HalowTuning m_tuning{};
    RadioRole m_role = RadioRole::sta;
    std::atomic<bool> m_on{false};
    std::atomic<bool> m_peer_up{false};
    link_status::RunningTotal m_tx_packets;
    link_status::RunningTotal m_tx_failed;
    std::variant<mmwlan_ap_args, mmwlan_sta_args> m_link_args;
    std::array<uint32_t, 64> m_rate_sent_seen{};
    std::optional<uint8_t> m_busiest_mcs;
};

} // namespace mrover
