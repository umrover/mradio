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

class HalowRadio final : public Radio {
public:
    struct Tuning {
        SubBand sub_band = SubBand::mid;
        halow::Bandwidth bandwidth = halow::Bandwidth::mhz8;
        uint16_t max_tx_power_dbm = 0;
        std::optional<uint8_t> mcs;
    };

    struct Config {
        BaseConfig base;
        Tuning tuning;
    };

    [[nodiscard]] bool init(const Config &config);
    // restarts the chip, since morselib reads these only at boot or association
    [[nodiscard]] bool retune(const Tuning &tuning);
    [[nodiscard]] bool reboot();

    SubBand sub_band() const;
    halow::Bandwidth bandwidth() const;
    // only a station keeps rate stats
    link_status::TxStats sample_tx_stats();

private:
    std::optional<int32_t> read_rssi() const override;
    [[nodiscard]] bool restart();
    [[nodiscard]] bool boot();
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
    link_status::RunningTotal m_queue_drops;
    std::array<uint32_t, 64> m_rate_sent_seen{};
    std::optional<uint8_t> m_busiest_mcs;
};

} // namespace mrover
