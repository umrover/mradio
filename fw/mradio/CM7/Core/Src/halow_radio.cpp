#include "halow_radio.hpp"

#include <cstdio>
#include <cstring>

#include "c_string.hpp"
#include "mmosal.h"
#include "stm32h7xx_hal.h"

namespace mrover {

namespace {

template <typename LinkArgs>
[[nodiscard]] bool fill_credentials(LinkArgs &args, const Radio::BaseConfig &base) {
    if (base.ssid.empty() || base.ssid.size() > MMWLAN_SSID_MAXLEN ||
        !copy_c_string(args.passphrase, base.passphrase)) {
        return false;
    }
    std::memcpy(args.ssid, base.ssid.data(), base.ssid.size());
    args.ssid_len = static_cast<uint16_t>(base.ssid.size());
    args.security_type = MMWLAN_SAE;
    args.passphrase_len = static_cast<uint16_t>(base.passphrase.size());
    return true;
}

bool succeeded(mmwlan_status status, const char *step) {
    if (status != MMWLAN_SUCCESS) {
        std::printf("halow: %s failed %d\n", step, static_cast<int>(status));
        return false;
    }
    return true;
}

} // namespace

bool HalowRadio::init(const Config &config) {
    const BaseConfig &base = config.base;
    if (!begin_init(base.role)) {
        return false;
    }
    m_sub_band = config.sub_band;
    m_bandwidth = config.bandwidth;
    m_max_tx_power_dbm = config.max_tx_power_dbm;
    bool credentials_fit = false;
    if (is_ap()) {
        mmwlan_ap_args ap_args = MMWLAN_AP_ARGS_INIT;
        credentials_fit = fill_credentials(ap_args, base);
        ap_args.sta_status_cb = on_station_change;
        ap_args.sta_status_cb_arg = this;
        m_link_args.emplace<mmwlan_ap_args>(ap_args);
    }
    else {
        mmwlan_sta_args sta_args = MMWLAN_STA_ARGS_INIT;
        credentials_fit = fill_credentials(sta_args, base);
        // remove exponential backoff
        sta_args.scan_interval_base_s = 1;
        sta_args.scan_interval_limit_s = 1;
        m_link_args.emplace<mmwlan_sta_args>(sta_args);
    }

    // filled before mmwlan_init so a bad config fails before the chip boots
    mmipal_init_args ip_args = MMIPAL_INIT_ARGS_DEFAULT;
    ip_args.mode = MMIPAL_STATIC;
    ip_args.ip6_mode = MMIPAL_IP6_DISABLED;
    if (!credentials_fit || !copy_c_string(ip_args.ip_addr, base.local_ip) ||
        !copy_c_string(ip_args.netmask, base.netmask) ||
        !copy_c_string(ip_args.gateway_addr, base.gateway)) {
        std::printf("halow: config has an empty or oversized field\n");
        return false;
    }

    mmwlan_init();
    if (!boot()) {
        return false;
    }

    mmwlan_version version{};
    if (mmwlan_get_version(&version) == MMWLAN_SUCCESS) {
        std::printf("halow: morselib %s fw %s chip %s\n", version.morselib_version,
                    version.morse_fw_version, version.morse_chip_id_string);
    }
    if (mmipal_init(&ip_args) != MMIPAL_SUCCESS) {
        std::printf("halow: ip init failed\n");
        return false;
    }
    mmipal_set_ext_link_status_callback(on_link_status, this);

    if (!start()) {
        return false;
    }
    finish_init();
    return true;
}

bool HalowRadio::set_band(halow::SubBand sub_band, halow::Bandwidth bandwidth) {
    if (!is_on()) {
        return false;
    }
    if (sub_band == m_sub_band && bandwidth == m_bandwidth) {
        return true;
    }

    m_sub_band = sub_band;
    m_bandwidth = bandwidth;
    return reboot();
}

bool HalowRadio::reboot() {
    if (!is_on()) {
        return false;
    }
    set_peer_up(false);
    const mmwlan_status shutdown_status = mmwlan_shutdown();
    if (shutdown_status == MMWLAN_TIMED_OUT) {
        // a timed out shutdown leaves morselib half torn down, which only an MCU reset recovers
        std::printf("halow: shutdown timed out, rebooting the MCU\n");
        mmosal_task_sleep(100);
        NVIC_SystemReset();
    }
    return succeeded(shutdown_status, "shutdown") && boot() && start();
}

// a shutdown drops the chip's settings, so every boot applies them again
bool HalowRadio::boot() {
    if (!succeeded(mmwlan_set_channel_list(&halow::channel_list(m_sub_band, m_bandwidth)),
                   "set channel list")) {
        return false;
    }
    const mmwlan_boot_args boot_args = MMWLAN_BOOT_ARGS_INIT;
    if (!succeeded(mmwlan_boot(&boot_args), "boot")) {
        return false;
    }
    if (m_max_tx_power_dbm != 0 &&
        !succeeded(mmwlan_override_max_tx_power(m_max_tx_power_dbm), "max tx power")) {
        return false;
    }
    return succeeded(mmwlan_set_power_save_mode(MMWLAN_PS_DISABLED), "power save disable");
}

halow::SubBand HalowRadio::sub_band() const { return m_sub_band; }

halow::Bandwidth HalowRadio::bandwidth() const { return m_bandwidth; }

std::optional<int32_t> HalowRadio::read_rssi() const {
    const int32_t rssi = mmwlan_get_rssi();
    if (rssi == INT32_MIN) {
        return std::nullopt;
    }
    return rssi;
}

bool HalowRadio::start() {
    const mmwlan_s1g_channel &channel = halow::operating_channel(m_sub_band, m_bandwidth);
    mmwlan_status status = MMWLAN_ERROR;
    if (auto *const ap_args = std::get_if<mmwlan_ap_args>(&m_link_args)) {
        ap_args->op_class = static_cast<uint16_t>(channel.global_operating_class);
        ap_args->s1g_chan_num = channel.s1g_chan_num;
        status = mmwlan_ap_enable(ap_args);
    }
    else if (auto *const sta_args = std::get_if<mmwlan_sta_args>(&m_link_args)) {
        status = mmwlan_sta_enable(sta_args, nullptr);
    }
    if (!succeeded(status, is_ap() ? "ap enable" : "sta enable")) {
        return false;
    }
    std::printf("halow: %s on %lu kHz at %u MHz, channel %u\n", is_ap() ? "ap" : "sta",
                static_cast<unsigned long>(channel.centre_freq_hz / 1000),
                static_cast<unsigned>(channel.bw_mhz), static_cast<unsigned>(channel.s1g_chan_num));
    return true;
}

void HalowRadio::on_station_change(const mmwlan_ap_sta_status *status, void *arg) {
    const bool authorized = status->state == MMWLAN_AP_STA_AUTHORIZED;
    std::printf("halow: station aid %u %s\n", static_cast<unsigned>(status->aid),
                authorized ? "authorized" : "not authorized");
    static_cast<HalowRadio *>(arg)->set_peer_up(authorized);
}

void HalowRadio::on_link_status(const mmipal_link_status *status, void *arg) {
    auto *const radio = static_cast<HalowRadio *>(arg);
    const bool up = status->link_state == MMIPAL_LINK_UP;
    std::printf("halow: link %s, ip %s\n", up ? "up" : "down", status->ip_addr);
    if (!radio->is_ap()) {
        radio->set_peer_up(up);
    }
}

} // namespace mrover
