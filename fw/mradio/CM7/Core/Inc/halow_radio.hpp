#pragma once

#include <cstdint>
#include <optional>
#include <variant>

#include "halow_bands.hpp"
#include "mmipal.h"
#include "mmwlan.h"
#include "radio.hpp"

namespace mrover {

class HalowRadio final : public Radio {
public:
    struct Config {
        BaseConfig base;
        halow::SubBand sub_band = halow::SubBand::mid;
        halow::Bandwidth bandwidth = halow::Bandwidth::mhz8;
        uint16_t max_tx_power_dbm = 0; // follows 1W FCC limit
    };

    [[nodiscard]] bool init(const Config &config);
    [[nodiscard]] bool set_band(halow::SubBand sub_band, halow::Bandwidth bandwidth);
    [[nodiscard]] bool reboot();

    halow::SubBand sub_band() const;
    halow::Bandwidth bandwidth() const;

private:
    std::optional<int32_t> read_rssi() const override;
    [[nodiscard]] bool boot();
    [[nodiscard]] bool start();
    static void on_station_change(const mmwlan_ap_sta_status *status, void *arg);
    static void on_link_status(const mmipal_link_status *status, void *arg);

    halow::SubBand m_sub_band = halow::SubBand::mid;
    halow::Bandwidth m_bandwidth = halow::Bandwidth::mhz8;
    uint16_t m_max_tx_power_dbm = 0;
    std::variant<mmwlan_ap_args, mmwlan_sta_args> m_link_args;
};

} // namespace mrover
