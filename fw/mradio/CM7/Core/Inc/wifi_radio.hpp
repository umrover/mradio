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

class WifiRadio final : public Radio {
public:
    using Band = WifiBand;

    struct Tuning { // TODO: make more consistent with halow_radio
        uint8_t channel = 36;
        uint8_t bw_mhz = 20;
    };

    struct Config {
        BaseConfig base;
        Band band = Band::ghz5;
        Tuning tuning;
        uint8_t tx_power_dbm = 20;
    };

    // needs the tcpip thread running
    [[nodiscard]] bool init(const Config &config);
    // the AP announces a move and its stations follow, but a new width restarts the AP
    [[nodiscard]] bool retune(const Tuning &tuning);
    [[nodiscard]] bool set_band(Band band, const Tuning &tuning);
    [[nodiscard]] bool set_tx_power(uint8_t dbm);
    [[nodiscard]] bool rejoin();
    // an AP rechecks its stations here, since a station leaving says nothing about the others
    void poll_peer();
    // true once CMD53s have failed for a while with no success between
    bool bus_stuck() const;

    std::optional<uint32_t> ping(std::string_view peer_ip, uint32_t timeout_ms) const;
    Band band() const;
    Tuning tuning() const;
    link_status::TxStats sample_tx_stats();

private:
    Signal read_signal() const override;
    cy_wcm_interface_t interface_type() const;
    [[nodiscard]] bool start_ap();
    [[nodiscard]] bool restart_ap();
    [[nodiscard]] bool apply_tx_power();
    [[nodiscard]] bool start_join();
    bool on_own_band() const;
    static void join_task(void *argument);
    static void on_event(cy_wcm_event_t event, cy_wcm_event_data_t *event_data);

    // keeps the monitor's WCM calls out while restart_ap tears WCM down
    osMutexId_t m_wcm_mutex = nullptr;
    std::atomic<Band> m_band = Band::ghz5;
    std::atomic<uint8_t> m_channel = 36;
    std::atomic<uint8_t> m_bw_mhz = 20;
    uint8_t m_tx_power_dbm =
        20; // TODO: Is the config doing anything if you just declare it again here?
    std::string_view m_local_ip;
    cy_wcm_ip_setting_t m_ip_settings{};
    cy_wcm_connect_params_t m_connect_params{};
    std::optional<whd_mac_t> m_client_mac;
    std::atomic<bool> m_joining = false;
    link_status::RunningTotal m_tx_packets;
    link_status::RunningTotal m_tx_failed;
};

} // namespace mrover
