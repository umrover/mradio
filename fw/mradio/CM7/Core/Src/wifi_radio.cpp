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
#include "tcpip_lock.hpp"
#include "whd_types.h"
#include "whd_wifi_api.h"
#include "whd_wlioctl.h"
#include "wifi_bt_if.h"

extern "C" {
// main.c keeps the handle but never calls MX_SDMMC1_SD_Init, the pal sets SDMMC1 up itself
extern SD_HandleTypeDef hsd1;
void stm32_cyhal_sdio_irq_handler(void);
extern volatile uint32_t stm32_cypal_sdio_failures_since_ok;
extern volatile uint32_t stm32_cypal_sdio_first_failure_ms;
// defined in cy_wcm.c but missing from its public header
cy_rslt_t cy_wcm_get_whd_interface(cy_wcm_interface_t interface_type, whd_interface_t *whd_iface);
// public in WHD but declared in its internal header
whd_result_t whd_wifi_set_iovar_value(whd_interface_t ifp, const char *iovar, uint32_t value);
}

static_assert(PBUF_LINK_ENCAPSULATION_HLEN >= WHD_LINK_HEADER,
              "lwipopts.h must leave room for the WHD headers in front of each frame");

namespace mrover {

namespace {

constexpr uint32_t JOIN_RETRY_MS = 1000;
constexpr uint8_t MAX_AP_CLIENTS = 8;
// about a second of beacons, so a station hears the move even if it misses a few
constexpr uint8_t CHANNEL_SWITCH_BEACONS = 10;
constexpr std::size_t STA_INFO_BUFFER_BYTES = 512;
constexpr uint32_t BUS_FAILURES_BEFORE_RESET = 3;
constexpr uint32_t BUS_FAILING_BEFORE_RESET_MS = 30000;

constexpr osThreadAttr_t JOIN_TASK_ATTRIBUTES = {
    .name = "wifi_join",
    .stack_size = 1024 * 4,
    .priority = static_cast<osPriority_t>(CY_WIFI_THREAD_PRIORITY),
};

// the connection manager's callback carries no argument, so it finds the radio here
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

cy_wcm_wifi_band_t to_wcm_band(WifiRadio::Band band) {
    return band == WifiRadio::Band::ghz2_4 ? CY_WCM_WIFI_BAND_2_4GHZ : CY_WCM_WIFI_BAND_5GHZ;
}

// the control channel goes in the low byte, then the width and which 20 MHz slice it is
uint16_t make_chanspec(WifiRadio::Band band, const WifiRadio::Tuning &tuning) {
    constexpr uint16_t BAND_5GHZ = 0xC000;
    constexpr uint16_t BW_20 = 0x1000;
    constexpr uint16_t BW_40 = 0x1800;
    constexpr uint16_t BW_80 = 0x2000;
    constexpr uint8_t SIDEBAND_SHIFT = 8;
    if (band == WifiRadio::Band::ghz2_4) {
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

// cy_network_mw_core makes each new Wi-Fi netif the default, which would pull HaLow's route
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

} // namespace

bool WifiRadio::init(const Config &config) {
    const BaseConfig &base = config.base;
    if (instance != nullptr || !begin_init(base.role)) {
        return false;
    }
    m_band = config.band;
    m_channel = config.tuning.channel;
    m_bw_mhz = config.tuning.bw_mhz;
    m_tx_power_dbm = config.tx_power_dbm;
    m_local_ip = base.local_ip;

    cy_wcm_ap_credentials_t credentials{};
    credentials.security = CY_WCM_SECURITY_WPA2_AES_PSK;
    const auto local = to_wcm_address(base.local_ip);
    const auto netmask = to_wcm_address(base.netmask);
    const auto gateway = to_wcm_address(base.gateway);
    if (!copy_c_string(credentials.SSID, base.ssid) ||
        !copy_c_string(credentials.password, base.passphrase) || base.passphrase.size() < 8 ||
        !local || !netmask || !gateway) {
        std::printf("wifi: config has an empty, oversized or malformed field\n");
        return false;
    }
    m_ip_settings = {.ip_address = *local, .gateway = *gateway, .netmask = *netmask};
    m_wcm_mutex = osMutexNew(nullptr);
    if (m_wcm_mutex == nullptr) {
        std::printf("wifi: mutex create failed\n");
        return false;
    }

    hsd1.Instance = SDMMC1;
    if (!succeeded(stm32_cypal_wifi_sdio_init(&hsd1), "sdio init")) {
        return false;
    }
    cy_wcm_config_t wcm_config{};
    wcm_config.interface = interface_type();
    if (!succeeded(cy_wcm_init(&wcm_config), "init")) {
        return false;
    }
    if (!is_ap()) {
        // the connection manager only toggles power save on 43907-class chips, so call WHD directly
        whd_interface_t interface = nullptr;
        if (!succeeded(cy_wcm_get_whd_interface(CY_WCM_INTERFACE_TYPE_STA, &interface),
                       "get whd interface") ||
            !succeeded(whd_wifi_disable_powersave(interface), "disable powersave")) {
            return false;
        }
    }
    instance = this;
    if (!succeeded(cy_wcm_register_event_callback(on_event), "event callback")) {
        return false;
    }

    m_connect_params.ap_credentials = credentials;
    m_connect_params.band = to_wcm_band(m_band);
    m_connect_params.static_ip_settings = &m_ip_settings;
    const char *const band_name = m_band == Band::ghz5 ? "5 GHz" : "2.4 GHz";
    const int ip_len = static_cast<int>(m_local_ip.size());
    if (is_ap()) {
        if (!start_ap()) {
            return false;
        }
    }
    else {
        if (!apply_tx_power()) {
            return false;
        }
        if (!start_join()) {
            return false;
        }
        std::printf("wifi: sta %.*s joining on %s\n", ip_len, m_local_ip.data(), band_name);
    }
    finish_init();
    return true;
}

bool WifiRadio::retune(const Tuning &tuning) {
    if (!is_on()) {
        return false;
    }
    const bool width_changed = tuning.bw_mhz != m_bw_mhz;
    m_channel = tuning.channel;
    m_bw_mhz = tuning.bw_mhz;
    if (!is_ap()) {
        return true;
    }
    // an announced width change stalls a station's firmware, so the AP restarts instead
    if (width_changed) {
        return restart_ap();
    }
    const MutexLock lock{m_wcm_mutex};
    whd_interface_t interface = nullptr;
    if (!succeeded(cy_wcm_get_whd_interface(interface_type(), &interface), "get whd interface")) {
        return false;
    }
    if (!succeeded(whd_wifi_switch_ap_chanspec(interface, make_chanspec(m_band, tuning),
                                               CHANNEL_SWITCH_BEACONS),
                   "channel switch")) {
        return false;
    }
    std::printf("wifi: ap moving to channel %u at %u MHz\n", static_cast<unsigned>(tuning.channel),
                static_cast<unsigned>(tuning.bw_mhz));
    return true;
}

bool WifiRadio::set_band(Band band, const Tuning &tuning) {
    if (!is_on()) {
        return false;
    }
    {
        const MutexLock lock{m_wcm_mutex};
        m_band = band;
        m_channel = tuning.channel;
        m_bw_mhz = tuning.bw_mhz;
        m_connect_params.band = to_wcm_band(band);
    }
    if (is_ap()) {
        return restart_ap();
    }
    return m_joining || rejoin();
}

bool WifiRadio::set_tx_power(uint8_t dbm) {
    if (!is_on()) {
        return false;
    }
    const MutexLock lock{m_wcm_mutex};
    m_tx_power_dbm = dbm;
    return apply_tx_power();
}

bool WifiRadio::start_ap() {
    cy_wcm_ap_config_t ap_config{};
    ap_config.ap_credentials = m_connect_params.ap_credentials;
    ap_config.band = m_connect_params.band;
    ap_config.channel = m_channel;
    ap_config.ip_settings = m_ip_settings;
    ap_config.chanspec = make_chanspec(m_band, tuning());
    {
        const DefaultNetifKeeper keep_halow_default;
        if (!succeeded(cy_wcm_start_ap(&ap_config), "ap start")) {
            return false;
        }
    }
    std::printf("wifi: ap %.*s on %s channel %u at %u MHz\n", static_cast<int>(m_local_ip.size()),
                m_local_ip.data(), m_band == Band::ghz5 ? "5 GHz" : "2.4 GHz",
                static_cast<unsigned>(m_channel), static_cast<unsigned>(m_bw_mhz));
    return apply_tx_power();
}

bool WifiRadio::restart_ap() {
    const MutexLock lock{m_wcm_mutex};
    set_peer_up(false);
    {
        const DefaultNetifKeeper keep_halow_default;
        if (!succeeded(cy_wcm_deinit(), "deinit")) {
            return false;
        }
    }
    cy_wcm_config_t wcm_config{};
    wcm_config.interface = interface_type();
    return succeeded(cy_wcm_init(&wcm_config), "init") &&
           succeeded(cy_wcm_register_event_callback(on_event), "event callback") && start_ap();
}

bool WifiRadio::apply_tx_power() {
    whd_interface_t interface = nullptr;
    if (!succeeded(cy_wcm_get_whd_interface(interface_type(), &interface), "get whd interface")) {
        return false;
    }
    constexpr uint32_t QUARTER_DBM_PER_DBM = 4;
    return succeeded(whd_wifi_set_iovar_value(interface, "qtxpower",
                                              uint32_t{m_tx_power_dbm} * QUARTER_DBM_PER_DBM),
                     "tx power");
}

void WifiRadio::poll_peer() {
    if (!is_on() || !is_ap()) {
        return;
    }
    const MutexLock lock{m_wcm_mutex};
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
    set_peer_up(m_client_mac.has_value());
}

bool WifiRadio::rejoin() {
    if (!is_on() || is_ap() || m_joining) {
        return false;
    }
    {
        const MutexLock lock{m_wcm_mutex};
        set_peer_up(false);
        const DefaultNetifKeeper keep_halow_default;
        // WCM fails to recognize when a link is dead and often tries to run a stale assoc for a
        // good while, force disconnect and reconnect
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
            const MutexLock lock{radio->m_wcm_mutex};
            params = radio->m_connect_params;
        }
        cy_rslt_t result = CY_RSLT_SUCCESS;
        {
            const DefaultNetifKeeper keep_halow_default;
            result = cy_wcm_connect_ap(&params, &address);
        }
        if (result == CY_RSLT_SUCCESS && radio->on_own_band()) {
            break;
        }
        if (result == CY_RSLT_SUCCESS) {
            std::printf("wifi: joined on the old band, leaving\n");
            const DefaultNetifKeeper keep_halow_default;
            static_cast<void>(succeeded(cy_wcm_disconnect_ap(), "disconnect"));
        }
        osDelay(JOIN_RETRY_MS);
    }
    // if a disconnect fails, peer up would be false
    // set peer up to true so packet failures are caught and connection is retried
    radio->set_peer_up(true);
    radio->m_joining = false;
    osThreadExit();
}

bool WifiRadio::on_own_band() const {
    constexpr uint32_t LAST_2_4GHZ_CHANNEL = 14;
    whd_interface_t interface = nullptr;
    uint32_t channel = 0;
    if (cy_wcm_get_whd_interface(CY_WCM_INTERFACE_TYPE_STA, &interface) != CY_RSLT_SUCCESS ||
        whd_wifi_get_channel(interface, &channel) != WHD_SUCCESS) {
        return true;
    }
    return (channel <= LAST_2_4GHZ_CHANNEL) == (m_band == Band::ghz2_4);
}

bool WifiRadio::bus_stuck() const {
    const uint32_t failures = stm32_cypal_sdio_failures_since_ok;
    const uint32_t first_failure_ms = stm32_cypal_sdio_first_failure_ms;
    return failures >= BUS_FAILURES_BEFORE_RESET &&
           HAL_GetTick() - first_failure_ms >= BUS_FAILING_BEFORE_RESET_MS;
}

cy_wcm_interface_t WifiRadio::interface_type() const {
    return is_ap() ? CY_WCM_INTERFACE_TYPE_AP : CY_WCM_INTERFACE_TYPE_STA;
}

WifiRadio::Band WifiRadio::band() const { return m_band; }

WifiRadio::Tuning WifiRadio::tuning() const { return {.channel = m_channel, .bw_mhz = m_bw_mhz}; }

link_status::TxStats WifiRadio::sample_tx_stats() {
    link_status::TxStats tx{.mcs = std::nullopt, .packets = std::nullopt, .failed = std::nullopt};
    const MutexLock lock{m_wcm_mutex};
    // an ioctl racing the join's netif setup hangs the join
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

Radio::Signal WifiRadio::read_signal() const {
    const MutexLock lock{m_wcm_mutex};
    whd_interface_t interface = nullptr;
    if (cy_wcm_get_whd_interface(interface_type(), &interface) != CY_RSLT_SUCCESS) {
        return {};
    }
    Signal signal;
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
    const MutexLock lock{m_wcm_mutex};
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
        instance->set_peer_up(true);
        std::printf("wifi: peer up\n");
        break;
    case CY_WCM_EVENT_DISCONNECTED:
        instance->set_peer_up(false);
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
}
