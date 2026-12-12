#include "wifi_radio.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "c_string.hpp"
#include "config.hpp"
#include "lwip/def.h"
#include "lwip/netif.h"
#include "mutex_lock.hpp"
#include "stm32_cyhal_sdio_probe.h"
#include "stm32h7xx_hal_sd.h"
#include "tcpip_lock.hpp"
#include "whd.h"
#include "whd_types.h"
#include "whd_types_int.h"
#include "whd_wifi_api.h"
#include "whd_wlioctl.h"
#include "wifi_bt_if.h"

extern "C" {
cy_rslt_t cy_wcm_get_whd_interface(cy_wcm_interface_t interface_type, whd_interface_t *whd_iface);
}

static_assert(PBUF_LINK_ENCAPSULATION_HLEN >= WHD_LINK_HEADER,
              "lwipopts.h must leave room for the WHD headers in front of each frame");

namespace mrover {

namespace {

SD_HandleTypeDef sdio_handle{};

constexpr uint32_t JOIN_RETRY_MS = 1000;
// longer than the 102.4 ms beacon interval, so a scan finds an AP that misses its probe
constexpr uint32_t SCAN_DWELL_MS = 120;
constexpr uint8_t MAX_AP_CLIENTS = 8;
constexpr std::size_t STA_INFO_BUFFER_BYTES = 512;

constexpr osThreadAttr_t JOIN_TASK_ATTRIBUTES = {
    .name = "wifi_join",
    .stack_size = 1024 * 4,
    .priority = static_cast<osPriority_t>(CY_WIFI_THREAD_PRIORITY),
};

// needs a pointer to this instance for callback
WifiRadio *instance = nullptr;

std::optional<cy_wcm_ip_address_t> to_wcm_address(std::string_view text) {
    const std::optional<uint32_t> address = config::parse_ipv4(text);
    if (!address) {
        return std::nullopt;
    }
    cy_wcm_ip_address_t wcm_address{};
    wcm_address.version = CY_WCM_IP_VER_V4;
    wcm_address.ip.v4 = lwip_htonl(*address);
    return wcm_address;
}

bool succeeded(cy_rslt_t result, const char *step) {
    if (result != CY_RSLT_SUCCESS) {
        std::printf("wifi: %s failed 0x%08lx\n", step, static_cast<unsigned long>(result));
        return false;
    }
    return true;
}

cy_wcm_wifi_band_t to_wcm_band(WifiBand band) {
    return band == WifiBand::ghz2_4 ? CY_WCM_WIFI_BAND_2_4GHZ : CY_WCM_WIFI_BAND_5GHZ;
}

// the control channel goes in the low byte, then the width and which 20 MHz slice it is
uint16_t make_chanspec(const WifiTuning &tuning) {
    constexpr uint16_t BAND_5GHZ = 0xC000;
    constexpr uint16_t BW_20 = 0x1000;
    constexpr uint16_t BW_40 = 0x1800;
    constexpr uint16_t BW_80 = 0x2000;
    constexpr uint8_t SIDEBAND_SHIFT = 8;
    if (tuning.band == WifiBand::ghz2_4) {
        if (tuning.bw_mhz == 20) {
            return BW_20 | tuning.channel;
        }
        return tuning.channel <= 7
                   ? static_cast<uint16_t>(BW_40 | (tuning.channel + 2U))
                   : static_cast<uint16_t>(BW_40 | (1U << SIDEBAND_SHIFT) | (tuning.channel - 2U));
    }
    if (tuning.bw_mhz == 20) {
        return BAND_5GHZ | BW_20 | tuning.channel;
    }
    const unsigned first_channel = tuning.channel >= 149 ? 149 : 36;
    const unsigned slices = tuning.bw_mhz / 20U;
    const unsigned slice = ((tuning.channel - first_channel) / 4U) % slices;
    const unsigned lowest_channel = tuning.channel - 4U * slice;
    const unsigned center_channel = lowest_channel + 2U * (slices - 1U);
    const uint16_t width = tuning.bw_mhz == 40 ? BW_40 : BW_80;
    return static_cast<uint16_t>(BAND_5GHZ | width | (slice << SIDEBAND_SHIFT) | center_channel);
}

// cy_network_mw_core makes wifi's netif the default
// this is to save and restore netif default around a call
class DefaultNetifKeeper {
public:
    DefaultNetifKeeper() {
        const TcpipCoreLock lock;
        m_saved = netif_default;
    }
    ~DefaultNetifKeeper() {
        const TcpipCoreLock lock;
        netif_set_default(m_saved);
    }
    DefaultNetifKeeper(const DefaultNetifKeeper &) = delete;
    DefaultNetifKeeper &operator=(const DefaultNetifKeeper &) = delete;

private:
    netif *m_saved = nullptr;
};

// AVD level 0 trips when VDDA, the +1V8 rail feeding the MCU and the SDIO pull-ups, falls below about 1.7 V
void start_rail_watch() {
    PWREx_AVDTypeDef avd{.AVDLevel = PWR_AVDLEVEL_0, .Mode = PWR_AVD_MODE_IT_RISING_FALLING};
    HAL_PWREx_ConfigAVD(&avd);
    HAL_PWREx_EnableAVD();
    HAL_NVIC_SetPriority(PVD_AVD_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(PVD_AVD_IRQn);
}

} // namespace

void print_sdio_probe() {
    static std::array<uint32_t, 8> printed{};
    const auto ok = [](uint32_t function, uint32_t write, uint32_t block) {
        return static_cast<uint32_t>(sdio_probe.ok[function][write][block]);
    };
    uint32_t failed = 0;
    for (uint32_t function = 0; function < 3; function++) {
        for (uint32_t write = 0; write < 2; write++) {
            for (uint32_t block = 0; block < 2; block++) {
                failed += sdio_probe.failed[function][write][block];
            }
        }
    }
    const std::array<uint32_t, 8> now{ok(1, 0, 0) + ok(1, 0, 1) + ok(1, 1, 0) + ok(1, 1, 1),
                                      ok(2, 0, 0) + ok(2, 0, 1),
                                      ok(2, 1, 0) + ok(2, 1, 1),
                                      failed,
                                      sdio_probe.cmd52_failed,
                                      sdio_probe.avd_below,
                                      sdio_probe.avd_recovered,
                                      sdio_probe.card_read_failures};
    if (now == printed) {
        return;
    }
    printed = now;
    std::printf("sdio: ok f1 %lu f2 rd %lu wr %lu, cmd53 failed %lu, cmd52 failed %lu, 1v8 below "
                "%lu recovered %lu, card read failed %lu\n",
                static_cast<unsigned long>(now[0]), static_cast<unsigned long>(now[1]),
                static_cast<unsigned long>(now[2]), static_cast<unsigned long>(now[3]),
                static_cast<unsigned long>(now[4]), static_cast<unsigned long>(now[5]),
                static_cast<unsigned long>(now[6]), static_cast<unsigned long>(now[7]));
}

bool WifiRadio::init(const RadioConfig &config, const WifiTuning &tuning) {
    if (m_mutex != nullptr || instance != nullptr) {
        return false;
    }
    m_role = config.role;
    m_tuning = tuning;
    m_mutex = osMutexNew(nullptr);
    m_tuning_mutex = osMutexNew(nullptr);
    if (m_mutex == nullptr || m_tuning_mutex == nullptr) {
        std::printf("wifi: mutex create failed\n");
        return false;
    }
    m_local_ip = config.local_ip;

    cy_wcm_ap_credentials_t credentials{};
    credentials.security = CY_WCM_SECURITY_WPA2_AES_PSK;
    const auto local = to_wcm_address(config.local_ip);
    const auto netmask = to_wcm_address(config.netmask);
    const auto gateway = to_wcm_address(config.gateway);
    if (!copy_c_string(credentials.SSID, config.ssid) ||
        !copy_c_string(credentials.password, config.passphrase) || config.passphrase.size() < 8 ||
        !local || !netmask || !gateway) {
        std::printf("wifi: config has an empty, oversized or malformed field\n");
        return false;
    }
    m_ip_settings = {.ip_address = *local, .gateway = *gateway, .netmask = *netmask};

    sdio_probe_init();
    start_rail_watch();
    sdio_handle.Instance = SDMMC1;
    if (!succeeded(stm32_cypal_wifi_sdio_init(&sdio_handle), "sdio init")) {
        return false;
    }
    cy_wcm_config_t wcm_config{};
    wcm_config.interface = interface_type();
    if (!succeeded(cy_wcm_init(&wcm_config), "init")) {
        return false;
    }
    if (!is_ap()) {
        whd_interface_t interface = nullptr;
        if (!succeeded(cy_wcm_get_whd_interface(CY_WCM_INTERFACE_TYPE_STA, &interface),
                       "get whd interface") ||
            !succeeded(whd_wifi_disable_powersave(interface), "disable powersave")) {
            return false;
        }
        static_cast<void>(succeeded(
            whd_wifi_set_ioctl_value(interface, WLC_SET_SCAN_UNASSOC_TIME, SCAN_DWELL_MS),
            "scan dwell"));
    }
    instance = this;
    if (!succeeded(cy_wcm_register_event_callback(on_event), "event callback")) {
        return false;
    }

    m_connect_params.ap_credentials = credentials;
    m_connect_params.static_ip_settings = &m_ip_settings;
    if (is_ap()) {
        if (!start_ap(m_tuning)) {
            return false;
        }
    }
    else {
        apply_tx_power(m_tuning.tx_power_dbm);
        if (!start_join()) {
            return false;
        }
        const std::string_view band = config::enum_to_name(m_tuning.band);
        std::printf("wifi: sta %.*s joining on %.*s GHz\n", static_cast<int>(m_local_ip.size()),
                    m_local_ip.data(), static_cast<int>(band.size()), band.data());
    }
    m_on = true;
    return true;
}

bool WifiRadio::retune(const WifiTuning &tuning) {
    if (!is_on()) {
        return false;
    }
    const MutexLock lock{m_mutex};
    if (is_ap()) {
        if (restart_ap(tuning)) {
            const MutexLock tuning_lock{m_tuning_mutex};
            m_tuning = tuning;
            return true;
        }
        if (!restart_ap(m_tuning)) {
            std::printf("wifi: restoring the previous tuning failed\n");
        }
        return false;
    }
    apply_tx_power(tuning.tx_power_dbm);
    {
        const MutexLock tuning_lock{m_tuning_mutex};
        m_tuning = tuning;
    }
    if (m_joining) {
        return true;
    }
    return reconnect();
}

bool WifiRadio::restart_ap(const WifiTuning &tuning) {
    m_peer_up = false;
    {
        const DefaultNetifKeeper keep_halow_default;
        if (!succeeded(cy_wcm_deinit(), "deinit")) {
            return false;
        }
    }
    cy_wcm_config_t wcm_config{};
    wcm_config.interface = interface_type();
    return succeeded(cy_wcm_init(&wcm_config), "init") &&
           succeeded(cy_wcm_register_event_callback(on_event), "event callback") &&
           start_ap(tuning);
}

bool WifiRadio::start_ap(const WifiTuning &tuning) {
    cy_wcm_ap_config_t ap_config{};
    ap_config.ap_credentials = m_connect_params.ap_credentials;
    ap_config.band = to_wcm_band(tuning.band);
    ap_config.channel = tuning.channel;
    ap_config.ip_settings = m_ip_settings;
    ap_config.chanspec = make_chanspec(tuning);
    {
        const DefaultNetifKeeper keep_halow_default;
        if (!succeeded(cy_wcm_start_ap(&ap_config), "ap start")) {
            return false;
        }
    }
    const std::string_view band = config::enum_to_name(tuning.band);
    std::printf("wifi: ap %.*s on %.*s GHz channel %u at %u MHz\n",
                static_cast<int>(m_local_ip.size()), m_local_ip.data(),
                static_cast<int>(band.size()), band.data(), static_cast<unsigned>(tuning.channel),
                static_cast<unsigned>(tuning.bw_mhz));
    apply_tx_power(tuning.tx_power_dbm);
    return true;
}

void WifiRadio::apply_tx_power(uint8_t dbm) {
    whd_interface_t interface = nullptr;
    if (!succeeded(cy_wcm_get_whd_interface(interface_type(), &interface), "get whd interface")) {
        return;
    }
    constexpr uint32_t QUARTER_DBM_PER_DBM = 4;
    static_cast<void>(succeeded(
        whd_wifi_set_iovar_value(interface, "qtxpower", uint32_t{dbm} * QUARTER_DBM_PER_DBM),
        "tx power"));
}

void WifiRadio::poll_peer() {
    if (!is_on() || !is_ap()) {
        return;
    }
    const MutexLock lock{m_mutex};
    std::array<cy_wcm_mac_t, MAX_AP_CLIENTS> clients{};
    if (cy_wcm_get_associated_client_list(clients.data(), MAX_AP_CLIENTS) != CY_RSLT_SUCCESS) {
        return;
    }
    const auto client = std::find_if(clients.begin(), clients.end(), [](const cy_wcm_mac_t &mac) {
        return std::any_of(std::begin(mac), std::end(mac),
                           [](uint8_t octet) { return octet != 0; });
    });
    m_client_mac.reset();
    if (client != clients.end()) {
        whd_mac_t mac{};
        std::copy(std::begin(*client), std::end(*client), std::begin(mac.octet));
        m_client_mac = mac;
    }
    m_peer_up = m_client_mac.has_value();
}

bool WifiRadio::rejoin() {
    if (!is_on() || is_ap() || m_joining) {
        return false;
    }
    const MutexLock lock{m_mutex};
    return reconnect();
}

bool WifiRadio::reconnect() {
    m_peer_up = false;
    {
        const DefaultNetifKeeper keep_halow_default;
        // WCM can keep running a stale association long after the link died
        if (!succeeded(cy_wcm_disconnect_ap(), "disconnect")) {
            std::printf("wifi: joining anyway\n");
        }
    }
    return start_join();
}

bool WifiRadio::start_join() {
    if (m_joining.exchange(true)) {
        return false;
    }
    if (osThreadNew(join_task, this, &JOIN_TASK_ATTRIBUTES) == nullptr) {
        m_joining = false;
        std::printf("wifi: join task create failed\n");
        return false;
    }
    return true;
}

void WifiRadio::join_task(void *argument) {
    auto *const radio = static_cast<WifiRadio *>(argument);
    for (;;) {
        cy_wcm_ip_address_t address{};
        cy_wcm_connect_params_t params{};
        {
            const MutexLock lock{radio->m_mutex};
            params = radio->m_connect_params;
            params.band = to_wcm_band(radio->m_tuning.band);
        }
        cy_rslt_t result = CY_RSLT_SUCCESS;
        {
            const DefaultNetifKeeper keep_halow_default;
            result = cy_wcm_connect_ap(&params, &address);
        }
        // the band can change while a connect runs, so it is checked against the current one
        if (succeeded(result, "join")) {
            if (radio->on_own_band()) {
                break;
            }
            std::printf("wifi: joined on the old band, leaving\n");
            const DefaultNetifKeeper keep_halow_default;
            static_cast<void>(succeeded(cy_wcm_disconnect_ap(), "disconnect"));
        }
        osDelay(JOIN_RETRY_MS);
    }
    radio->m_peer_up = true;
    radio->m_joining = false;
    osThreadExit();
}

bool WifiRadio::on_own_band() const {
    constexpr uint32_t LAST_2_4GHZ_CHANNEL = 14;
    const MutexLock lock{m_mutex};
    whd_interface_t interface = nullptr;
    uint32_t channel = 0;
    if (cy_wcm_get_whd_interface(CY_WCM_INTERFACE_TYPE_STA, &interface) != CY_RSLT_SUCCESS ||
        whd_wifi_get_channel(interface, &channel) != WHD_SUCCESS) {
        return true;
    }
    return (channel <= LAST_2_4GHZ_CHANNEL) == (m_tuning.band == WifiBand::ghz2_4);
}

cy_wcm_interface_t WifiRadio::interface_type() const {
    return is_ap() ? CY_WCM_INTERFACE_TYPE_AP : CY_WCM_INTERFACE_TYPE_STA;
}

link_status::TxStats WifiRadio::sample_tx_stats() {
    link_status::TxStats tx{.mcs = std::nullopt, .packets = std::nullopt, .failed = std::nullopt};
    const MutexLock lock{m_mutex};
    if (!is_on() || !is_peer_up()) {
        return tx;
    }
    if (!is_ap()) {
        cy_wcm_wlan_statistics_t stats{};
        if (cy_wcm_get_wlan_statistics(interface_type(), &stats) == CY_RSLT_SUCCESS) {
            tx.packets = m_tx_packets.add(stats.tx_packets);
            tx.failed = m_tx_failed.add(stats.tx_failed);
        }
        return tx;
    }
    // the firmware rejects a buffer shorter than its own sta_info, which outgrew WHD's copy
    whd_interface_t interface = nullptr;
    if (!m_client_mac ||
        cy_wcm_get_whd_interface(interface_type(), &interface) != CY_RSLT_SUCCESS) {
        return tx;
    }
    std::array<uint8_t, STA_INFO_BUFFER_BYTES> response{};
    whd_mac_t client = *m_client_mac;
    if (whd_wifi_get_iovar_buffer_with_param(interface, "sta_info", &client, sizeof client,
                                             response.data(), response.size()) != WHD_SUCCESS) {
        return tx;
    }
    sta_info_t info{};
    std::memcpy(&info, response.data(), sizeof info);
    tx.packets = m_tx_packets.add(info.tx_pkts);
    tx.failed = m_tx_failed.add(info.tx_failures);
    return tx;
}

WifiTuning WifiRadio::tuning() const {
    const MutexLock tuning_lock{m_tuning_mutex};
    return m_tuning;
}

RadioSignal WifiRadio::signal() const {
    if (!is_peer_up()) {
        return {};
    }
    const MutexLock lock{m_mutex};
    whd_interface_t interface = nullptr;
    if (cy_wcm_get_whd_interface(interface_type(), &interface) != CY_RSLT_SUCCESS) {
        return {};
    }
    RadioSignal signal;
    if (is_ap()) {
        int32_t rssi = 0;
        if (m_client_mac &&
            whd_wifi_get_ap_client_rssi(interface, &rssi, &*m_client_mac) == WHD_SUCCESS) {
            signal.rssi_dbm = rssi;
        }
    }
    else {
        cy_wcm_associated_ap_info_t info{};
        if (cy_wcm_get_associated_ap_info(&info) == CY_RSLT_SUCCESS) {
            signal.rssi_dbm = info.signal_strength;
        }
    }
    uint32_t noise = 0;
    if (whd_wifi_get_ioctl_value(interface, WLC_GET_PHY_NOISE, &noise) == WHD_SUCCESS) {
        signal.noise_dbm = static_cast<int32_t>(noise);
    }
    return signal;
}

std::optional<uint32_t> WifiRadio::ping(std::string_view peer_ip, uint32_t timeout_ms) const {
    auto address = to_wcm_address(peer_ip);
    if (!is_on() || !is_peer_up() || !address) {
        return std::nullopt;
    }
    uint32_t elapsed_ms = 0;
    const MutexLock lock{m_mutex};
    if (cy_wcm_ping(interface_type(), &*address, timeout_ms, &elapsed_ms) != CY_RSLT_SUCCESS) {
        return std::nullopt;
    }
    return elapsed_ms;
}

void WifiRadio::on_event(cy_wcm_event_t event, cy_wcm_event_data_t * /*event_data*/) {
    if (instance == nullptr) {
        return;
    }
    switch (event) {
    case CY_WCM_EVENT_CONNECTED:
    case CY_WCM_EVENT_RECONNECTED:
    case CY_WCM_EVENT_STA_JOINED_SOFTAP:
        instance->m_peer_up = true;
        std::printf("wifi: peer up\n");
        break;
    case CY_WCM_EVENT_DISCONNECTED:
        instance->m_peer_up = false;
        std::printf("wifi: peer down\n");
        break;
    case CY_WCM_EVENT_STA_LEFT_SOFTAP:
        std::printf("wifi: a station left\n");
        break;
    default:
        break;
    }
}

} // namespace mrover

extern "C" {
void SDMMC1_IRQHandler(void) { stm32_cyhal_sdio_irq_handler(); }

void PVD_AVD_IRQHandler(void) {
    __HAL_PWR_PVD_EXTI_CLEAR_FLAG();
    if (__HAL_PWR_GET_FLAG(PWR_FLAG_AVDO)) {
        sdio_probe.avd_below = sdio_probe.avd_below + 1;
    }
    else {
        sdio_probe.avd_recovered = sdio_probe.avd_recovered + 1;
    }
    sdio_probe.avd_last_tick_ms = HAL_GetTick();
}
}
