#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string_view>

#include "cmsis_os2.h"
#include "cy_wcm.h"
#include "link_status.hpp"
#include "links.hpp"
#include "radio.hpp"
#include "whd_types.h"

namespace mrover {

// Configurable wifi fields
struct WifiTuning {
    WifiBand band = WifiBand::ghz5;
    uint8_t channel = 36;
    uint8_t bw_mhz = 20;
    uint8_t tx_power_dbm = 20;

    bool operator==(const WifiTuning &) const = default;
};

class WifiRadio {
public:
    WifiRadio() = default;
    WifiRadio(const WifiRadio &) = delete;
    WifiRadio &operator=(const WifiRadio &) = delete;

    bool init(const RadioConfig &config, const WifiTuning &tuning);

    // Change wifi config
    bool retune(const WifiTuning &tuning);
    bool rejoin(); // for the station to explicitly drop and reconnect
    WifiTuning tuning() const; // Get current config

    // Status and performance functions
    bool is_on() const { return m_on; }
    bool is_peer_up() const { return m_peer_up; }
    bool is_joining() const { return m_joining; }
    RadioSignal signal() const;
    link_status::TxStats sample_tx_stats();

    // Alive checks
    void poll_peer(); // Only for AP, checks if each station is up
    std::optional<uint32_t> ping(std::string_view peer_ip, uint32_t timeout_ms) const; // pings a peer

private:
    // Utilities
    bool is_ap() const { return m_role == RadioRole::ap; }
    cy_wcm_interface_t interface_type() const;
    bool restart_ap(const WifiTuning &tuning);
    bool start_ap(const WifiTuning &tuning);
    void apply_tx_power(uint8_t dbm); // Change tx power
    bool reconnect();
    bool start_join();
    static void join_task(void *argument);
    bool on_own_band() const; // Check if current channel is for the correct wifi band
    static void on_event(cy_wcm_event_t event, cy_wcm_event_data_t *event_data); // Callback wifi events (ex. peer joins, leaves, etc.)

    osMutexId_t m_mutex = nullptr;
    osMutexId_t m_tuning_mutex = nullptr; // acquire AFTER m_mutex
    WifiTuning m_tuning{};
    RadioRole m_role = RadioRole::sta;
    std::atomic<bool> m_on{false};
    std::atomic<bool> m_peer_up{false};
    link_status::RunningTotal m_tx_packets;
    link_status::RunningTotal m_tx_failed;
    std::string_view m_local_ip;
    cy_wcm_ip_setting_t m_ip_settings{};
    cy_wcm_connect_params_t m_connect_params{};
    std::optional<whd_mac_t> m_client_mac;
    std::atomic<bool> m_joining = false;
};

void print_sdio_probe();

} // namespace mrover
