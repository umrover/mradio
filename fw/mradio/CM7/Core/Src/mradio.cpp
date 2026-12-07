#include "mradio.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "EthBridge.hpp"
#include "cmsis_os2.h"
#include "control.hpp"
#include "eth.hpp"
#include "halow_bands.hpp"
#include "halow_radio.hpp"
#include "led.hpp"
#include "link_status.hpp"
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

// off the PC's 192.168.1.0/24 dev port, which the Ethernet side uses
constexpr char HALOW_AP_IP[] = "192.168.2.1";
constexpr char HALOW_STA_IP[] = "192.168.2.2";
constexpr char WIFI_AP_IP[] = "192.168.3.1";
constexpr char WIFI_STA_IP[] = "192.168.3.2";

constexpr char LINK_PASSPHRASE[] = "VfObEUO4AdCjb7X5BwvM";

constexpr uint32_t PING_INTERVAL_MS = 1000;
constexpr uint32_t PING_POLL_MS = 50;
constexpr uint32_t WIFI_PING_TIMEOUT_MS = 500;

// association lingers
constexpr uint32_t LINK_STALE_MS = 3 * PING_INTERVAL_MS;

// a rebooted AP keeps acking a STA it has forgotten, which only a new association clears
constexpr uint32_t REJOIN_AFTER_MS = 10 * PING_INTERVAL_MS;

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
std::atomic<Link> active_wifi_link = Link::wifi_5;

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

const config::Wifi &band_settings(const config::Config &config) {
    return config.wifi_band == WifiBand::ghz2_4 ? config.wifi_2_4 : config.wifi_5;
}

PacketPriority to_packet_priority(config::Priority priority) {
    switch (priority) {
    case config::Priority::high:
        return PacketPriority::HIGH;
    case config::Priority::medium:
        return PacketPriority::MEDIUM;
    case config::Priority::low:
        return PacketPriority::LOW;
    }
    return PacketPriority::LOW;
}

void sync_port_rules(const std::vector<config::PortRule> &rules) {
    static_assert(config::MAX_PORT_RULES == MAX_PORT_RULES);
    std::array<PortRule, MAX_PORT_RULES> shared_rules{};
    const std::size_t count = std::min(rules.size(), shared_rules.size());
    for (std::size_t i = 0; i < count; ++i) {
        shared_rules[i] = {
            .priority = to_packet_priority(rules[i].priority),
            .port_begin = rules[i].port_begin,
            .port_end = rules[i].port_end,
        };
    }
    set_port_rules(shared_rules.data(), count);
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
    for (;;) {
        mmosal_task_sleep(PING_POLL_MS);
        const uint32_t now_ms = HAL_GetTick();
        if (!is_ap()) {
            // a STA with its link down is already scanning
            if (!quiet_since_ms.has_value() || heard_recently(last_reply_ms) ||
                !radio.is_peer_up()) {
                quiet_since_ms = now_ms;
            }
            if (now_ms - *quiet_since_ms > REJOIN_AFTER_MS) {
                std::printf("halow: no replies for %lu ms, rejoining\n",
                            static_cast<unsigned long>(now_ms - *quiet_since_ms));
                quiet_since_ms.reset();
                if (!radio.rejoin()) {
                    std::printf("halow: rejoin failed\n");
                }
                continue;
            }
        }
        if (now_ms - last_sample_ms >= PING_INTERVAL_MS) {
            last_sample_ms = now_ms;
            link_status::count_traffic(Link::halow, halow_local_ip());
            link_status::set_tx_stats(Link::halow, radio.sample_tx_stats());
        }
        mmping_stats(&stats);
        const bool new_session =
            stats.ping_total_count < pings_seen || stats.ping_recv_count < replies_seen;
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
    std::optional<uint32_t> quiet_since_ms;
    Link monitored_link = active_wifi_link;
    for (;;) {
        osDelay(PING_INTERVAL_MS);
        const Link link = active_wifi_link;
        if (link != monitored_link) {
            monitored_link = link;
            sent = 0;
            replies = 0;
            last_reply_ms.reset();
            quiet_since_ms.reset();
        }
        if (wifi.bus_stuck()) {
            // a dead chip, or a bus the SDIO abort could not clear, recovers only through a reset
            std::printf("wifi: bus keeps failing, rebooting the MCU\n");
            osDelay(100);
            NVIC_SystemReset();
        }
        // force rejoin
        if (!is_ap()) {
            const uint32_t now_ms = HAL_GetTick();
            if (!quiet_since_ms.has_value() || heard_recently(last_reply_ms) ||
                !wifi.is_peer_up()) {
                quiet_since_ms = now_ms;
            }
            if (now_ms - *quiet_since_ms > REJOIN_AFTER_MS) {
                std::printf("wifi: no replies for %lu ms, rejoining\n",
                            static_cast<unsigned long>(now_ms - *quiet_since_ms));
                quiet_since_ms.reset();
                if (!wifi.rejoin()) {
                    std::printf("wifi: rejoin failed\n");
                }
            }
        }
        wifi.poll_peer();
        link_status::count_traffic(link, wifi_local_ip());
        link_status::set_tx_stats(link, wifi.sample_tx_stats());
        link_status::set_up(link, wifi.is_peer_up() && heard_recently(last_reply_ms));
        if (!wifi.is_peer_up()) {
            continue;
        }
        ++sent;
        const std::optional<uint32_t> rtt_ms = wifi.ping(peer, WIFI_PING_TIMEOUT_MS);
        if (rtt_ms.has_value()) {
            last_reply_ms = HAL_GetTick();
            ++replies;
        }
        const Radio::Signal signal = wifi.signal();
        const std::optional<int32_t> rssi = signal.rssi_dbm;
        link_status::record_heartbeats(link, sent, replies, rtt_ms);
        link_status::set_signal(link, rssi, signal.noise_dbm);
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
    const HalowRadio::Config halow_config = {
        .base =
            {
                .role = radio_role(),
                .ssid = "mradio_range",
                .passphrase = LINK_PASSPHRASE,
                .local_ip = halow_local_ip(),
                .gateway = HALOW_AP_IP,
            },
        .tuning = halow_tuning(settings),
    };
    if (!radio.init(halow_config)) {
        return false;
    }
    if (osThreadNew(halow_monitor_task, nullptr, &HALOW_MONITOR_ATTRIBUTES) == nullptr) {
        std::printf("halow: monitor task create failed\n");
        return false;
    }
    link_status::set_active(Link::halow, true);
    led::set_initialized(Link::halow, true);
    return true;
}

bool init_wifi() {
    const config::Config config = config::current();
    const config::Wifi &settings = band_settings(config);
    active_wifi_link = wifi_link(config.wifi_band);
    const WifiRadio::Config wifi_config = {
        .base =
            {
                .role = radio_role(),
                .ssid = "mradio_wifi",
                .passphrase = LINK_PASSPHRASE,
                .local_ip = wifi_local_ip(),
                .gateway = WIFI_AP_IP,
            },
        .band = config.wifi_band,
        .tuning = wifi_tuning(settings),
        .tx_power_dbm = static_cast<uint8_t>(settings.tx_power_dbm),
    };
    if (!wifi.init(wifi_config)) {
        return false;
    }
    if (osThreadNew(wifi_monitor_task, nullptr, &WIFI_MONITOR_ATTRIBUTES) == nullptr) {
        std::printf("wifi: monitor task create failed\n");
        return false;
    }
    link_status::set_active(active_wifi_link, true);
    led::set_initialized(active_wifi_link, true);
    return true;
}

void switch_wifi_band(WifiBand band, const config::Wifi &settings) {
    if (!wifi.is_on()) {
        return;
    }
    const Link old_link = active_wifi_link;
    const Link new_link = wifi_link(band);
    link_status::set_active(old_link, false);
    led::set_initialized(old_link, false);
    active_wifi_link = new_link;
    link_status::set_active(new_link, true);
    led::set_initialized(new_link, true);
    std::printf("wifi: moving to %s GHz\n", config::wifi_band_name(band).data());
    if (!wifi.set_band(band, wifi_tuning(settings))) {
        std::printf("wifi: band switch failed\n");
    }
}

} // namespace

std::string_view peer_ip(Link link) {
    if (link == Link::halow) {
        return halow_peer_ip();
    }
    return link == active_wifi_link ? wifi_peer_ip() : "";
}

void apply_config(const config::Config &before, const config::Config &after) {
    if (before.tunnel_link != after.tunnel_link) {
        eth::set_tunnel_link(after.tunnel_link);
        std::printf("eth: tunnel now sends over %s\n",
                    config::tunnel_link_name(after.tunnel_link).data());
    }
    const config::Halow &halow_before = before.halow;
    const config::Halow &halow_after = after.halow;
    if ((halow_before.sub_band != halow_after.sub_band ||
         halow_before.bw_mhz != halow_after.bw_mhz ||
         halow_before.tx_power_dbm != halow_after.tx_power_dbm ||
         halow_before.mcs != halow_after.mcs) &&
        !radio.retune(halow_tuning(halow_after))) {
        std::printf("halow: retune failed\n");
    }
    const config::Wifi &wifi_before = band_settings(before);
    const config::Wifi &wifi_after = band_settings(after);
    if (before.wifi_band != after.wifi_band) {
        switch_wifi_band(after.wifi_band, wifi_after);
    }
    else if ((wifi_before.channel != wifi_after.channel ||
              wifi_before.bw_mhz != wifi_after.bw_mhz) &&
             !wifi.retune(wifi_tuning(wifi_after))) {
        std::printf("wifi: retune failed\n");
    }
    if (wifi_before.tx_power_dbm != wifi_after.tx_power_dbm &&
        !wifi.set_tx_power(static_cast<uint8_t>(wifi_after.tx_power_dbm))) {
        std::printf("wifi: tx power change failed\n");
    }
    sync_port_rules(after.port_rules);
}

config::Config running_config() {
    config::Config running = config::current();
    if (radio.is_on()) {
        running.halow.sub_band = radio.sub_band();
        running.halow.bw_mhz = 1 << static_cast<int>(radio.bandwidth());
    }
    if (wifi.is_on()) {
        const WifiRadio::Tuning wifi_running = wifi.tuning();
        config::Wifi &running_wifi =
            wifi.band() == WifiBand::ghz2_4 ? running.wifi_2_4 : running.wifi_5;
        running_wifi.channel = wifi_running.channel;
        running_wifi.bw_mhz = wifi_running.bw_mhz;
    }
    return running;
}

void init() {
    mm_logging_init();
    mmhal_init();
    config::init();
    sync_port_rules(config::current().port_rules);
    eth::set_tunnel_link(config::current().tunnel_link);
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
