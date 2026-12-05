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

class HalowRadio final : public Radio { // TODO: Anything that's common should be declared in super class
public:
    struct Tuning { // TODO: make more consistent with wifi_radio
        SubBand sub_band = SubBand::mid;
        halow::Bandwidth bandwidth = halow::Bandwidth::mhz8; // TODO: why is this an enum for halow but an int for wifi?
        uint16_t max_tx_power_dbm = 0;
        std::optional<uint8_t> mcs;
    };

    struct Config {
        BaseConfig base;
        Tuning tuning;
    };

    [[nodiscard]] bool init(const Config &config);
    // drops the link while the settings change, so a station rejoins
    [[nodiscard]] bool retune(const Tuning &tuning);
    // station only, drops the association and scans for the AP again
    [[nodiscard]] bool rejoin();

    // TODO: No way to set tx power for halow?
    SubBand sub_band() const;
    halow::Bandwidth bandwidth() const;
    link_status::TxStats sample_tx_stats();

private:
    Signal read_signal() const override;
    [[nodiscard]] bool boot();
    [[nodiscard]] bool apply_tuning();
    [[nodiscard]] bool start();
    static void on_station_change(const mmwlan_ap_sta_status *status, void *arg);
    static void on_link_status(const mmipal_link_status *status, void *arg);

    osMutexId_t m_mutex = nullptr;
    std::atomic<SubBand> m_sub_band = SubBand::mid;
    std::atomic<halow::Bandwidth> m_bandwidth = halow::Bandwidth::mhz8;
    uint16_t m_max_tx_power_dbm = 0;
    std::optional<uint8_t> m_mcs;
    std::variant<mmwlan_ap_args, mmwlan_sta_args> m_link_args;

    link_status::RunningTotal m_tx_packets;
    link_status::RunningTotal m_tx_failed;
    std::array<uint32_t, 64> m_rate_sent_seen{};
    std::optional<uint8_t> m_busiest_mcs;
};

} // namespace mrover
