#include "mradio.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "cmsis_os2.h"
#include "control.hpp"
#include "halow_bands.hpp"
#include "halow_radio.hpp"
#include "led.hpp"
#include "link_status.hpp"
#include "link_test.hpp"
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

constexpr bool LINK_TEST_ENABLED = LINK_TEST != 0;

// off the PC's 192.168.1.0/24 dev port, which the Ethernet side uses
constexpr char HALOW_AP_IP[] = "192.168.2.1";
constexpr char HALOW_STA_IP[] = "192.168.2.2";
constexpr char WIFI_AP_IP[] = "192.168.3.1";
constexpr char WIFI_STA_IP[] = "192.168.3.2";

// the IF573 runs one band at a time, so wifi_2_4 stays config only
constexpr WifiRadio::Band WIFI_BAND = WifiRadio::Band::ghz5;
constexpr Link WIFI_LINK = Link::wifi_5;

constexpr uint32_t PING_INTERVAL_MS = 1000;
constexpr uint32_t PING_POLL_MS = 50;
constexpr uint32_t WIFI_PING_TIMEOUT_MS = 500;

// association lingers for a while after a peer dies, so a link only counts as up while heartbeats
// come back, and three missed in a row take it down
constexpr uint32_t LINK_STALE_MS = 3 * PING_INTERVAL_MS;

// a rebooted AP keeps acking a STA it has forgotten, which only a chip reboot clears
constexpr uint32_t REJOIN_AFTER_MS = 10 * PING_INTERVAL_MS;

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

bool heard_recently(std::optional<uint32_t> last_reply_ms) {
    return last_reply_ms.has_value() && HAL_GetTick() - *last_reply_ms <= LINK_STALE_MS;
}

bool is_ap() { return config::boot_role() == config::Role::base; }
Radio::Role radio_role() { return is_ap() ? Radio::Role::ap : Radio::Role::sta; }
const char *role_name() { return is_ap() ? "ap" : "sta"; }
const char *halow_local_ip() { return is_ap() ? HALOW_AP_IP : HALOW_STA_IP; }
const char *halow_peer_ip() { return is_ap() ? HALOW_STA_IP : HALOW_AP_IP; }
const char *wifi_local_ip() { return is_ap() ? WIFI_AP_IP : WIFI_STA_IP; }
const char *wifi_peer_ip() { return is_ap() ? WIFI_STA_IP : WIFI_AP_IP; }

// config validates every range, so the narrowing casts below cannot truncate
HalowRadio::Tuning halow_tuning(const config::Halow &halow) {
    return {.sub_band = halow.sub_band,
            .bandwidth = halow::bandwidth_from_mhz(static_cast<uint32_t>(halow.bw_mhz)),
            .max_tx_power_dbm = static_cast<uint16_t>(halow.tx_power_dbm),
            .mcs = halow.mcs ? std::optional{static_cast<uint8_t>(*halow.mcs)} : std::nullopt};
}

WifiRadio::Tuning wifi_tuning(const config::Wifi &wifi_settings) {
    return {.channel = static_cast<uint8_t>(wifi_settings.channel),
            .bw_mhz = static_cast<uint8_t>(wifi_settings.bw_mhz)};
}

bool start_ping() {
    mmping_args args = MMPING_ARGS_DEFAULT;
    std::strncpy(args.ping_src, halow_local_ip(), sizeof args.ping_src - 1);
    std::strncpy(args.ping_target, halow_peer_ip(), sizeof args.ping_target - 1);
    args.ping_interval_ms = PING_INTERVAL_MS;
    if (mmping_start(&args) == 0) {
        std::printf("halow: ping start failed\n");
        return false;
    }
    std::printf("halow: %s %s pinging %s every %lu ms\n", role_name(), halow_local_ip(),
                halow_peer_ip(), static_cast<unsigned long>(PING_INTERVAL_MS));
    return true;
}

void halow_monitor_task(void *) {
    uint32_t replies_seen = 0;
    uint32_t pings_seen = 0;
    uint32_t replies_total = 0;
    uint32_t pings_total = 0;
    std::optional<uint32_t> last_reply_ms;
    std::optional<uint32_t> quiet_since_ms;
    uint32_t last_sample_ms = HAL_GetTick() - PING_INTERVAL_MS;
    struct mmping_stats stats{};
    uint32_t sessions_seen = link_test::ping_sessions();
    for (;;) {
        mmosal_task_sleep(PING_POLL_MS);
        const uint32_t now_ms = HAL_GetTick();
        if (!is_ap()) {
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
        if (now_ms - last_sample_ms >= PING_INTERVAL_MS) {
            last_sample_ms = now_ms;
            link_status::count_traffic(Link::halow, halow_local_ip());
            link_status::set_tx_stats(Link::halow, radio.sample_tx_stats());
        }
        // the link test starts a new ping session every window, which zeroes the counts
        const uint32_t sessions = link_test::ping_sessions();
        mmping_stats(&stats);
        if ((sessions & 1) != 0 || link_test::ping_sessions() != sessions) {
            continue;
        }
        const bool new_session = sessions != sessions_seen || stats.ping_total_count < pings_seen ||
                                 stats.ping_recv_count < replies_seen;
        sessions_seen = sessions;
        const uint32_t new_pings =
            new_session ? stats.ping_total_count : stats.ping_total_count - pings_seen;
        const uint32_t new_replies =
            new_session ? stats.ping_recv_count : stats.ping_recv_count - replies_seen;
        pings_seen = stats.ping_total_count;
        replies_seen = stats.ping_recv_count;
        pings_total += new_pings;
        replies_total += new_replies;
        if (new_replies > 0) {
            last_reply_ms = HAL_GetTick();
        }
        link_status::set_up(Link::halow, radio.is_peer_up() && heard_recently(last_reply_ms));
        link_status::record_heartbeats(
            Link::halow, pings_total, replies_total,
            stats.ping_recv_count > 0 ? std::optional{stats.ping_avg_time_ms} : std::nullopt);
        if (new_replies == 0) {
            continue;
        }
        const Radio::Signal signal = radio.signal();
        const std::optional<int32_t> rssi = signal.rssi_dbm;
        link_status::set_signal(Link::halow, rssi, signal.noise_dbm);
        std::printf("halow: reply %lu/%lu avg %lu ms", static_cast<unsigned long>(replies_total),
                    static_cast<unsigned long>(pings_total),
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
        wifi.poll_peer();
        link_status::count_traffic(WIFI_LINK, wifi_local_ip());
        link_status::set_tx_stats(WIFI_LINK, wifi.sample_tx_stats());
        link_status::set_up(WIFI_LINK, wifi.is_peer_up() && heard_recently(last_reply_ms));
        if (!wifi.is_peer_up()) {
            continue;
        }
        ++sent;
        const std::optional<uint32_t> rtt_ms = wifi.ping(peer, WIFI_PING_TIMEOUT_MS);
        if (rtt_ms.has_value()) {
            last_reply_ms = HAL_GetTick();
            ++replies;
        }
        link_test::record_ping(WIFI_LINK, rtt_ms);
        const Radio::Signal signal = wifi.signal();
        const std::optional<int32_t> rssi = signal.rssi_dbm;
        link_status::record_heartbeats(WIFI_LINK, sent, replies, rtt_ms);
        link_status::set_signal(WIFI_LINK, rssi, signal.noise_dbm);
        if (!rtt_ms.has_value()) {
            std::printf("wifi: no reply from %s, %lu/%lu\n", peer,
                        static_cast<unsigned long>(replies), static_cast<unsigned long>(sent));
            continue;
        }
        std::printf("wifi: reply %lu/%lu %lu ms", static_cast<unsigned long>(replies),
                    static_cast<unsigned long>(sent), static_cast<unsigned long>(*rtt_ms));
        if (rssi.has_value()) {
            std::printf(" rssi %ld dBm", static_cast<long>(*rssi));
        }
        std::printf("\n");
    }
}

bool init_halow() {
    const config::Halow settings = config::current().halow;
    const std::string passphrase = config::passphrase();
    const HalowRadio::Config halow_config = {
        .base =
            {
                .role = radio_role(),
                .ssid = "mradio_range",
                .passphrase = passphrase,
                .local_ip = halow_local_ip(),
                .gateway = HALOW_AP_IP,
            },
        .tuning = halow_tuning(settings),
    };
    if (!radio.init(halow_config)) {
        return false;
    }
    // the link test pings in its own windows, and mmping runs one session at a time
    const bool pinging = LINK_TEST_ENABLED
                             ? link_test::init({.link = Link::halow,
                                                .radio = &radio,
                                                .local_ip = halow_local_ip(),
                                                .peer_ip = halow_peer_ip(),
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
    link_status::set_active(Link::halow, true);
    led::mark_initialized(Link::halow);
    return true;
}

bool init_wifi() {
    const config::Wifi settings = config::current().wifi_5;
    const std::string passphrase = config::passphrase();
    const WifiRadio::Config wifi_config = {
        .base =
            {
                .role = radio_role(),
                .ssid = "mradio_wifi",
                .passphrase = passphrase,
                .local_ip = wifi_local_ip(),
                .gateway = WIFI_AP_IP,
            },
        .band = WIFI_BAND,
        .tuning = wifi_tuning(settings),
        .tx_power_dbm = static_cast<uint8_t>(settings.tx_power_dbm),
    };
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
    link_status::set_active(WIFI_LINK, true);
    led::mark_initialized(WIFI_LINK);
    return true;
}

} // namespace

std::string_view peer_ip(Link link) {
    if (link == Link::halow) {
        return halow_peer_ip();
    }
    return link == WIFI_LINK ? wifi_peer_ip() : "";
}

void apply_config(const config::Config &before, const config::Config &after) {
    const config::Halow &halow_before = before.halow;
    const config::Halow &halow_after = after.halow;
    if ((halow_before.sub_band != halow_after.sub_band || halow_before.bw_mhz != halow_after.bw_mhz ||
         halow_before.tx_power_dbm != halow_after.tx_power_dbm || halow_before.mcs != halow_after.mcs) &&
        !radio.retune(halow_tuning(halow_after))) {
        std::printf("halow: retune failed\n");
    }
    const config::Wifi &wifi_before = before.wifi_5;
    const config::Wifi &wifi_after = after.wifi_5;
    if ((wifi_before.channel != wifi_after.channel || wifi_before.bw_mhz != wifi_after.bw_mhz) &&
        !wifi.retune(wifi_tuning(wifi_after))) {
        std::printf("wifi: retune failed\n");
    }
    if (wifi_before.tx_power_dbm != wifi_after.tx_power_dbm &&
        !wifi.set_tx_power(static_cast<uint8_t>(wifi_after.tx_power_dbm))) {
        std::printf("wifi: tx power change failed\n");
    }
}

config::Config running_config() {
    config::Config running = config::current();
    if (radio.is_on()) {
        running.halow.sub_band = radio.sub_band();
        running.halow.bw_mhz = 1 << static_cast<int>(radio.bandwidth());
    }
    if (wifi.is_on()) {
        const WifiRadio::Tuning wifi_running = wifi.tuning();
        running.wifi_5.channel = wifi_running.channel;
        running.wifi_5.bw_mhz = wifi_running.bw_mhz;
    }
    return running;
}

void init() {
    mm_logging_init();
    mmhal_init();
    config::init();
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
    if (!web::init()) {
        std::printf("web: not initialized\n");
        return;
    }
    if (!init_wifi()) {
        std::printf("wifi: not initialized\n");
        return;
    }
    if (!control::init()) {
        std::printf("control: not initialized\n");
        return;
    }

    // turn on system LED after init
    led::mark_system_ready();
}

} // namespace mrover

extern "C" {
void PostInit() { mrover::init(); }
}
