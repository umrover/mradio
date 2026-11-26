#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "cmsis_os2.h"
#include "cy_wcm.h"
#include "radio.hpp"

namespace mrover {

// Ezurio Sona IF573 over SDIO, through Infineon's connection manager
class WifiRadio final : public Radio {
public:
    enum class Band : uint8_t { ghz2_4, ghz5 };

    struct Config {
        BaseConfig base;
        Band band = Band::ghz5;
        uint8_t channel = 36; // the AP picks the channel, the station follows it
    };

    // needs the tcpip thread running, a station keeps joining in the background after this
    [[nodiscard]] bool start(const Config &config);

    // round trip in ms, null on timeout or with no peer
    std::optional<uint32_t> ping(std::string_view peer_ip, uint32_t timeout_ms) const;

private:
    std::optional<int32_t> read_rssi() const override;
    [[nodiscard]] bool start_ap(const Config &config);
    [[nodiscard]] bool start_join_task(const Config &config);
    static void join_task(void *argument);
    static void on_event(cy_wcm_event_t event, cy_wcm_event_data_t *event_data);

    cy_wcm_ip_setting_t m_ip_settings{};
    cy_wcm_connect_params_t m_connect_params{};
};

} // namespace mrover
