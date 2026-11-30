#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>

#include "cmsis_os2.h"
#include "halow_bands.hpp"
#include "halow_radio.hpp"
#include "led.hpp"
#include "link_status.hpp"
#include "link_test.hpp"
#include "lwip/def.h"
#include "main.h"
#include "mcu_temp.hpp"
#include "mmhal_os.h"
#include "mmlog.h"
#include "mmosal.h"
#include "mmping.h"
#include "web.hpp"
#include "wifi_radio.hpp"

namespace mrover {
namespace {

// TODO: demo only, from the cmake, remove later
constexpr HalowRadio::Role ROLE =
    HALOW_DEFAULT_ROLE_AP != 0 ? HalowRadio::Role::ap : HalowRadio::Role::sta;
constexpr halow::SubBand SUB_BAND = static_cast<halow::SubBand>(HALOW_SUB_BAND_INDEX);
constexpr halow::Bandwidth BANDWIDTH = HALOW_BW_MHZ == 1   ? halow::Bandwidth::mhz1
                                       : HALOW_BW_MHZ == 2 ? halow::Bandwidth::mhz2
                                       : HALOW_BW_MHZ == 4 ? halow::Bandwidth::mhz4
                                                           : halow::Bandwidth::mhz8;
constexpr bool LINK_TEST_ENABLED = LINK_TEST != 0;

// off the PC's 192.168.1.0/24 dev port, which the Ethernet side uses
constexpr char AP_IP[] = "192.168.2.1";
constexpr char STA_IP[] = "192.168.2.2";

constexpr uint32_t PING_INTERVAL_MS = 1000;
constexpr uint32_t PING_POLL_MS = 50;

// association lingers for a while after a peer dies, so a link only counts as up while heartbeats
// come back, and three missed in a row take it down
constexpr uint32_t LINK_STALE_MS = 3 * PING_INTERVAL_MS;

// a rebooted AP keeps acking a STA it has forgotten, which only a chip reboot clears
constexpr uint32_t REJOIN_AFTER_MS = 10 * PING_INTERVAL_MS;

bool heard_recently(std::optional<uint32_t> last_reply_ms) {
    return last_reply_ms.has_value() && HAL_GetTick() - *last_reply_ms <= LINK_STALE_MS;
}

constexpr bool is_ap() { return ROLE == HalowRadio::Role::ap; }
constexpr const char *role_name() { return is_ap() ? "ap" : "sta"; }
constexpr const char *local_ip() { return is_ap() ? AP_IP : STA_IP; }
constexpr const char *peer_ip() { return is_ap() ? STA_IP : AP_IP; }

constexpr char WIFI_AP_IP[] = "192.168.3.1";
constexpr char WIFI_STA_IP[] = "192.168.3.2";
constexpr uint32_t WIFI_PING_TIMEOUT_MS = 500;

constexpr const char *wifi_local_ip() { return is_ap() ? WIFI_AP_IP : WIFI_STA_IP; }
constexpr const char *wifi_peer_ip() { return is_ap() ? WIFI_STA_IP : WIFI_AP_IP; }

constexpr config::Net ETH_NET = {
    .ip = LWIP_MAKEU32(192, 168, 1, is_ap() ? 10 : 11),
    .mask = LWIP_MAKEU32(255, 255, 255, 0),
};

constexpr HalowRadio::Config RADIO_CONFIG = {
    .base =
        {
            .role = ROLE,
            .ssid = "mradio_range",
            .passphrase = "12345678",
            .local_ip = local_ip(),
            .gateway = AP_IP,
        },
    .sub_band = SUB_BAND,
    .bandwidth = BANDWIDTH,
    .max_tx_power_dbm = HALOW_TX_POWER_DBM,
};

// the channel comes from the saved wifi_5 config in init_wifi
constexpr WifiRadio::Config WIFI_CONFIG = {
    .base =
        {
            .role = is_ap() ? WifiRadio::Role::ap : WifiRadio::Role::sta,
            .ssid = "mradio_wifi",
            .passphrase = "12345678",
            .local_ip = wifi_local_ip(),
            .gateway = WIFI_AP_IP,
        },
    .band = WifiRadio::Band::ghz5,
};
constexpr config::Link WIFI_LINK =
    WIFI_CONFIG.band == WifiRadio::Band::ghz5 ? config::Link::wifi_5 : config::Link::wifi_2_4;

// stack_size is in bytes
constexpr osThreadAttr_t HALOW_MONITOR_ATTRIBUTES = {
    .name = "halow_monitor",
    .stack_size = 1024 * 4,
    .priority = osPriorityNormal,
};

constexpr osThreadAttr_t WIFI_MONITOR_ATTRIBUTES = {
    .name = "wifi_monitor",
    .stack_size = 1024 * 4,
    .priority = static_cast<osPriority_t>(CY_WIFI_THREAD_PRIORITY),
};

HalowRadio radio;
WifiRadio wifi;

bool start_ping() {
    mmping_args args = MMPING_ARGS_DEFAULT;
    std::strncpy(args.ping_src, local_ip(), sizeof args.ping_src - 1);
    std::strncpy(args.ping_target, peer_ip(), sizeof args.ping_target - 1);
    args.ping_interval_ms = PING_INTERVAL_MS;
    if (mmping_start(&args) == 0) {
        std::printf("halow: ping start failed\n");
        return false;
    }
    std::printf("halow: %s %s pinging %s every %lu ms\n", role_name(), local_ip(), peer_ip(),
                static_cast<unsigned long>(PING_INTERVAL_MS));
    return true;
}

void halow_monitor_task(void *) {
    uint32_t replies_seen = 0;
    uint32_t pings_seen = 0;
    std::optional<uint32_t> last_reply_ms;
    std::optional<uint32_t> quiet_since_ms;
    struct mmping_stats stats{};
    for (;;) {
        mmosal_task_sleep(PING_POLL_MS);
        if (!is_ap()) {
            const uint32_t now_ms = HAL_GetTick();
            // a STA with its link down is already scanning, and a reboot mid scan can hang
            if (!quiet_since_ms.has_value() || heard_recently(last_reply_ms) ||
                !radio.is_peer_up()) {
                quiet_since_ms = now_ms;
            }
            if (now_ms - *quiet_since_ms > REJOIN_AFTER_MS) {
                std::printf("halow: no replies for %lu ms, rebooting\n",
                            static_cast<unsigned long>(now_ms - *quiet_since_ms));
                quiet_since_ms.reset();
                if (!radio.reboot()) {
                    std::printf("halow: reboot failed\n");
                }
                continue;
            }
        }
        mmping_stats(&stats);
        // the link test starts a new ping session every window, which zeroes the counts
        if (stats.ping_total_count < pings_seen) {
            replies_seen = 0;
        }
        pings_seen = stats.ping_total_count;
        if (stats.ping_recv_count != replies_seen) {
            last_reply_ms = HAL_GetTick();
        }
        link_status::set_up(config::Link::halow,
                            radio.is_peer_up() && heard_recently(last_reply_ms));
        link_status::record_heartbeats(
            config::Link::halow, stats.ping_total_count, stats.ping_recv_count,
            stats.ping_recv_count > 0 ? std::optional{stats.ping_avg_time_ms} : std::nullopt);
        if (stats.ping_recv_count == replies_seen) {
            continue;
        }
        replies_seen = stats.ping_recv_count;
        const std::optional<int32_t> rssi = radio.rssi_dbm();
        link_status::set_rssi(config::Link::halow, rssi);
        std::printf("halow: reply %lu/%lu avg %lu ms", static_cast<unsigned long>(replies_seen),
                    static_cast<unsigned long>(stats.ping_total_count),
                    static_cast<unsigned long>(stats.ping_avg_time_ms));
        if (rssi.has_value()) {
            std::printf(" rssi %ld dBm", static_cast<long>(*rssi));
        }
        std::printf("\n");
    }
}
void wifi_monitor_task(void *) {
    const char *const peer = wifi_peer_ip();
    uint32_t sent = 0;
    uint32_t replies = 0;
    std::optional<uint32_t> last_reply_ms;
    for (;;) {
        osDelay(PING_INTERVAL_MS);
        link_status::set_up(WIFI_LINK, wifi.is_peer_up() && heard_recently(last_reply_ms));
        if (!wifi.is_peer_up()) {
            continue;
        }
        ++sent;
        const std::optional<uint32_t> rtt_ms = wifi.ping(peer, WIFI_PING_TIMEOUT_MS);
        if (rtt_ms.has_value()) {
            last_reply_ms = HAL_GetTick();
        }
        link_test::record_ping(WIFI_LINK, rtt_ms);
        const std::optional<int32_t> rssi = wifi.rssi_dbm();
        link_status::record_heartbeats(WIFI_LINK, sent, replies + (rtt_ms ? 1 : 0), rtt_ms);
        link_status::set_rssi(WIFI_LINK, rssi);
        if (!rtt_ms.has_value()) {
            std::printf("wifi: no reply from %s, %lu/%lu\n", peer,
                        static_cast<unsigned long>(replies), static_cast<unsigned long>(sent));
            continue;
        }
        ++replies;
        std::printf("wifi: reply %lu/%lu %lu ms", static_cast<unsigned long>(replies),
                    static_cast<unsigned long>(sent), static_cast<unsigned long>(*rtt_ms));
        if (rssi.has_value()) {
            std::printf(" rssi %ld dBm", static_cast<long>(*rssi));
        }
        std::printf("\n");
    }
}

bool init_halow() {
    if (!radio.init(RADIO_CONFIG)) {
        return false;
    }
    // the link test pings in its own windows, and mmping runs one session at a time
    const bool pinging = LINK_TEST_ENABLED
                             ? link_test::init({.link = config::Link::halow,
                                                .radio = &radio,
                                                .local_ip = local_ip(),
                                                .peer_ip = peer_ip(),
                                                .is_ap = is_ap(),
                                                .flood = LINK_TEST_FLOOD != 0,
                                                .flood_rate_kbps = LINK_TEST_RATE_KBPS})
                             : start_ping();
    if (!pinging) {
        return false;
    }
    if (osThreadNew(halow_monitor_task, nullptr, &HALOW_MONITOR_ATTRIBUTES) == nullptr) {
        std::printf("halow: monitor task create failed\n");
        return false;
    }
    led::mark_initialized(config::Link::halow);
    return true;
}

bool init_wifi() {
    WifiRadio::Config wifi_config = WIFI_CONFIG;
    // config validates the channel range, so it fits a byte
    wifi_config.channel = static_cast<uint8_t>(config::current().wifi_5.channel);
    if (!wifi.init(wifi_config)) {
        return false;
    }
    if (LINK_TEST_ENABLED && !link_test::init({.link = WIFI_LINK,
                                               .radio = &wifi,
                                               .local_ip = wifi_local_ip(),
                                               .peer_ip = wifi_peer_ip(),
                                               .is_ap = is_ap(),
                                               .flood = LINK_TEST_FLOOD != 0,
                                               .flood_rate_kbps = LINK_TEST_WIFI_RATE_KBPS})) {
        return false;
    }
    if (osThreadNew(wifi_monitor_task, nullptr, &WIFI_MONITOR_ATTRIBUTES) == nullptr) {
        std::printf("wifi: monitor task create failed\n");
        return false;
    }
    led::mark_initialized(WIFI_LINK);
    return true;
}
} // namespace

void init() {
    mm_logging_init();
    mmhal_init();
    std::printf("\nmradio, role %s, built " __DATE__ " " __TIME__ "\n", role_name());

    if (!led::init()) {
        std::printf("led: task create failed\n");
    }
    if (!mcu_temp::init()) {
        std::printf("temp: not initialized\n");
    }

    // we use morse' instance of tcpip_init, needs to start first
    if (!init_halow()) {
        std::printf("halow: not initialized\n");
        return;
    }
    if (!web::init(ETH_NET)) {
        std::printf("web: not initialized\n");
        return;
    }
    if (!init_wifi()) {
        std::printf("wifi: not initialized\n");
        return;
    }

    // turn on system LED after init
    led::mark_system_ready();
}
} // namespace mrover

extern "C" {
void PostInit() { mrover::init(); }
}
