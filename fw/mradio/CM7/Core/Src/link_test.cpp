#include "link_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "c_string.hpp"
#include "lwip/def.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "mmosal.h"
#include "mmping.h"
#include "mmwlan.h"
#include "mmwlan_stats.h"
#include "tcpip_lock.hpp"
#include "uptime.hpp"

namespace mrover::link_test {
namespace {

constexpr uint16_t FLOOD_PORT = 5001;
constexpr uint16_t FLOOD_PAYLOAD = 1460;
constexpr uint32_t FLOOD_READY_TIMEOUT_MS = 100;
// caps the token bucket so a stall cannot bank a burst, while a 1 ms sleep still meets the rate
constexpr uint32_t FLOOD_MIN_BURST_BYTES = 4U * FLOOD_PAYLOAD;
constexpr uint64_t FLOOD_BURST_MS = 2;
constexpr uint32_t WINDOW_MS = 5000;
constexpr uint32_t PING_INTERVAL_MS = 1000;
constexpr uint32_t TASK_STACK_WORDS = 1024;
// a backward jump larger than this means the sender restarted and its ids began again at 0
constexpr int64_t REORDER_WINDOW = 64;
constexpr uint32_t MAX_RATES = 64;
constexpr std::size_t ADDRESS_CAPACITY = 16;

struct LinkState {
    std::array<char, ADDRESS_CAPACITY> local_addr{};
    std::array<char, ADDRESS_CAPACITY> peer_addr{};
    Config settings{};
    bool started = false;

    std::atomic<uint32_t> rx_bytes{0};
    std::atomic<uint32_t> rx_packets{0};
    std::atomic<uint32_t> lost_packets{0};
    std::atomic<uint32_t> out_of_order_packets{0};
    std::atomic<uint32_t> tx_bytes{0};
    std::atomic<uint32_t> tx_stalls{0};
    std::atomic<uint32_t> tx_errors{0};

    std::atomic<uint32_t> pings_sent{0};
    std::atomic<uint32_t> pings_acked{0};
    std::atomic<uint32_t> ping_rtt_total_ms{0};

    // only touched on the tcpip thread
    bool synced = false;
    int64_t expected_id = 0;

    uptime::LoadMark load_mark{};

    bool is_halow() const { return settings.link == Link::halow; }
};

std::array<LinkState, LINK_COUNT> links{};

LinkState *state_of(Link link) {
    const auto index = static_cast<std::size_t>(link);
    return index < links.size() ? &links[index] : nullptr;
}

const char *link_name(Link link) {
    switch (link) {
    case Link::halow:
        return "halow";
    case Link::wifi_2_4:
        return "wifi_2_4";
    case Link::wifi_5:
        return "wifi_5";
    }
    return "unknown";
}

void track_sequence(LinkState &state, int64_t id) {
    if (!state.synced) {
        state.synced = true;
    }
    else if (id > state.expected_id) {
        state.lost_packets.fetch_add(static_cast<uint32_t>(id - state.expected_id),
                                     std::memory_order_relaxed);
    }
    else if (id < state.expected_id && state.expected_id - id <= REORDER_WINDOW) {
        state.out_of_order_packets.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    state.expected_id = id + 1;
}

void on_flood_packet(void *arg, udp_pcb * /*pcb*/, pbuf *packet, const ip_addr_t * /*addr*/,
                     u16_t /*port*/) {
    LinkState &state = *static_cast<LinkState *>(arg);
    state.rx_bytes.fetch_add(packet->tot_len, std::memory_order_relaxed);
    state.rx_packets.fetch_add(1, std::memory_order_relaxed);
    uint32_t id_network_order = 0;
    if (pbuf_copy_partial(packet, &id_network_order, sizeof id_network_order, 0) ==
        sizeof id_network_order) {
        // iperf senders mark the last datagram of a session by negating its id
        int64_t id = static_cast<int32_t>(lwip_ntohl(id_network_order));
        if (id < 0) {
            id = -id;
        }
        track_sequence(state, id);
    }
    pbuf_free(packet);
}

bool flood_budget_allows_frame(uint32_t rate_kbps, uint32_t &budget_bytes,
                               uint32_t &refilled_at_ms) {
    if (rate_kbps == 0) {
        return true;
    }
    const uint32_t now_ms = mmosal_get_time_ms();
    const uint64_t refill = uint64_t{now_ms - refilled_at_ms} * rate_kbps / 8;
    refilled_at_ms = now_ms;
    const uint64_t burst_bytes =
        std::max<uint64_t>(FLOOD_MIN_BURST_BYTES, rate_kbps * FLOOD_BURST_MS / 8);
    budget_bytes = static_cast<uint32_t>(std::min(budget_bytes + refill, burst_bytes));
    if (budget_bytes < FLOOD_PAYLOAD) {
        return false;
    }
    budget_bytes -= FLOOD_PAYLOAD;
    return true;
}

// the wifi driver drops frames past its queue without telling lwIP, so only halow can push back
bool wait_tx_ready(LinkState &state) {
    if (!state.is_halow()) {
        mmosal_task_yield();
        return true;
    }
    // waiting here instead of inside the netif keeps the tcpip core lock free for rx
    if (mmwlan_tx_wait_until_ready(FLOOD_READY_TIMEOUT_MS) != MMWLAN_SUCCESS) {
        state.tx_stalls.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void flood_task(void *arg) {
    LinkState &state = *static_cast<LinkState *>(arg);
    ip_addr_t peer{};
    if (ipaddr_aton(state.peer_addr.data(), &peer) == 0) {
        std::printf("link test: bad peer %s\n", state.peer_addr.data());
        return;
    }
    udp_pcb *pcb = nullptr;
    {
        const TcpipCoreLock lock;
        pcb = udp_new();
    }
    if (pcb == nullptr) {
        std::printf("link test: flood pcb alloc failed\n");
        return;
    }

    uint32_t next_id = 0;
    uint32_t budget_bytes = 0;
    uint32_t refilled_at_ms = mmosal_get_time_ms();
    for (;;) {
        if (!state.settings.radio->is_peer_up()) {
            mmosal_task_sleep(100);
            continue;
        }
        if (!flood_budget_allows_frame(state.settings.flood_rate_kbps, budget_bytes,
                                       refilled_at_ms)) {
            mmosal_task_sleep(1);
            continue;
        }
        if (!wait_tx_ready(state)) {
            continue;
        }
        err_t err = ERR_MEM;
        {
            const TcpipCoreLock lock;
            pbuf *const packet = pbuf_alloc(PBUF_TRANSPORT, FLOOD_PAYLOAD, PBUF_RAM);
            if (packet != nullptr) {
                std::memset(packet->payload, 0, FLOOD_PAYLOAD);
                const uint32_t id_network_order = lwip_htonl(next_id);
                std::memcpy(packet->payload, &id_network_order, sizeof id_network_order);
                err = udp_sendto(pcb, packet, &peer, FLOOD_PORT);
                pbuf_free(packet);
            }
        }
        if (err == ERR_OK) {
            state.tx_bytes.fetch_add(FLOOD_PAYLOAD, std::memory_order_relaxed);
            ++next_id;
        }
        else {
            state.tx_errors.fetch_add(1, std::memory_order_relaxed);
            mmosal_task_sleep(1);
        }
    }
}

using RateText = std::array<char, 32>;

// rate_info packs the width as a power of two, then the MCS, then the guard interval
RateText format_rate(uint32_t info) {
    RateText text{};
    std::snprintf(text.data(), text.size(), "mcs%u %uMHz %s",
                  static_cast<unsigned>((info >> MMWLAN_RC_STATS_RATE_INFO_RATE_OFFSET) & 0xFU),
                  1U << ((info >> MMWLAN_RC_STATS_RATE_INFO_BW_OFFSET) & 0xFU),
                  ((info >> MMWLAN_RC_STATS_RATE_INFO_GUARD_OFFSET) & 1U) != 0 ? "sgi" : "lgi");
    return text;
}

struct RateWindow {
    bool known = false;
    uint32_t busiest_info = 0;
    uint32_t sent = 0;
    uint32_t success = 0;
};

// cumulative rc counters from the previous window, reset when the rate table changes size
std::array<uint32_t, MAX_RATES> previous_sent{};
std::array<uint32_t, MAX_RATES> previous_success{};
uint32_t previous_entries = 0;

// morselib only keeps rate stats for the station side
RateWindow sample_rates() {
    RateWindow window{};
    mmwlan_rc_stats *const stats = mmwlan_get_rc_stats();
    if (stats == nullptr) {
        previous_entries = 0;
        return window;
    }
    const uint32_t entries = stats->n_entries < MAX_RATES ? stats->n_entries : MAX_RATES;
    const bool same_table = entries == previous_entries;
    uint32_t busiest_sent = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        // a rejoin restarts the counters without resizing the table
        const bool continued = same_table && stats->total_sent[i] >= previous_sent[i] &&
                               stats->total_success[i] >= previous_success[i];
        const uint32_t sent = stats->total_sent[i] - (continued ? previous_sent[i] : 0);
        const uint32_t success = stats->total_success[i] - (continued ? previous_success[i] : 0);
        window.sent += sent;
        window.success += success;
        if (same_table && sent >= 20) {
            std::printf("link test rate: %s sent %lu ok %lu\n",
                        format_rate(stats->rate_info[i]).data(), static_cast<unsigned long>(sent),
                        static_cast<unsigned long>(success));
        }
        if (sent > busiest_sent) {
            busiest_sent = sent;
            window.busiest_info = stats->rate_info[i];
            window.known = true;
        }
        previous_sent[i] = stats->total_sent[i];
        previous_success[i] = stats->total_success[i];
    }
    previous_entries = entries;
    mmwlan_free_rc_stats(stats);
    return window;
}

void start_ping_window(const LinkState &state) {
    mmping_args args = MMPING_ARGS_DEFAULT;
    std::strncpy(args.ping_src, state.local_addr.data(), sizeof args.ping_src - 1);
    std::strncpy(args.ping_target, state.peer_addr.data(), sizeof args.ping_target - 1);
    args.ping_interval_ms = PING_INTERVAL_MS;
    args.ping_count = WINDOW_MS / PING_INTERVAL_MS;
    static_cast<void>(mmping_start(&args));
}

struct PingWindow {
    uint32_t received = 0;
    uint32_t total = 0;
    uint32_t avg_ms = 0;
};

PingWindow take_recorded_pings(LinkState &state) {
    PingWindow ping{};
    ping.total = state.pings_sent.exchange(0, std::memory_order_relaxed);
    ping.received = state.pings_acked.exchange(0, std::memory_order_relaxed);
    const uint32_t rtt_total_ms = state.ping_rtt_total_ms.exchange(0, std::memory_order_relaxed);
    ping.avg_ms = ping.received == 0 ? 0 : rtt_total_ms / ping.received;
    return ping;
}

// one printf per line, since another task's line can land between two calls
void print_window(LinkState &state, uint32_t window_ms, const PingWindow &ping,
                  const RateWindow &rates, uint32_t cpu_pct) {
    const uint64_t sent_bytes = state.tx_bytes.exchange(0, std::memory_order_relaxed);
    const uint64_t received_bytes = state.rx_bytes.exchange(0, std::memory_order_relaxed);

    std::array<char, 16> rssi_text{"na"};
    const std::optional<int32_t> rssi = state.settings.radio->signal().rssi_dbm;
    if (rssi.has_value()) {
        std::snprintf(rssi_text.data(), rssi_text.size(), "%ld", static_cast<long>(*rssi));
    }
    const RateText rate_text = rates.known ? format_rate(rates.busiest_info) : RateText{"na"};

    std::printf(
        "link test %s %s: t=%lus tx %lu kbps rx %lu kbps pkts %lu lost %lu ooo %lu ping %lu/%lu "
        "avg %lu ms rssi %s rate %s att %lu ok %lu stall %lu err %lu cpu %lu%%\n",
        link_name(state.settings.link), state.settings.is_ap ? "ap" : "sta",
        static_cast<unsigned long>(mmosal_get_time_ms() / 1000),
        static_cast<unsigned long>(sent_bytes * 8 / window_ms),
        static_cast<unsigned long>(received_bytes * 8 / window_ms),
        static_cast<unsigned long>(state.rx_packets.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long>(state.lost_packets.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long>(
            state.out_of_order_packets.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long>(ping.received), static_cast<unsigned long>(ping.total),
        static_cast<unsigned long>(ping.avg_ms), rssi_text.data(), rate_text.data(),
        static_cast<unsigned long>(rates.sent), static_cast<unsigned long>(rates.success),
        static_cast<unsigned long>(state.tx_stalls.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long>(state.tx_errors.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long>(cpu_pct));
}

// cumulative since boot, so drops between windows show as the difference
void print_datapath_stats() {
    mmwlan_stats_umac_data stats{};
    if (mmwlan_get_umac_stats(&stats) != MMWLAN_SUCCESS) {
        return;
    }
    std::printf("link test stats: rxq drop %lu txq drop %lu rx alloc fail %lu rx read fail %lu "
                "reorder overflow %lu timeout %lu outdated %lu retransmit %lu "
                "tx skbq timeout %lu tx status timeout %lu\n",
                static_cast<unsigned long>(stats.datapath_rxq_frames_dropped),
                static_cast<unsigned long>(stats.datapath_txq_frames_dropped),
                static_cast<unsigned long>(stats.datapath_driver_rx_alloc_failures),
                static_cast<unsigned long>(stats.datapath_driver_rx_read_failures),
                static_cast<unsigned long>(stats.datapath_rx_reorder_overflow),
                static_cast<unsigned long>(stats.datapath_rx_reorder_timedout),
                static_cast<unsigned long>(stats.datapath_rx_reorder_outdated_drops),
                static_cast<unsigned long>(stats.datapath_rx_reorder_retransmit_drops),
                static_cast<unsigned long>(stats.datapath_driver_tx_skbq_timeout),
                static_cast<unsigned long>(stats.datapath_driver_tx_pending_status_timeout));
}

PingWindow run_ping_window(LinkState &state) {
    if (!state.is_halow()) {
        mmosal_task_sleep(WINDOW_MS);
        return take_recorded_pings(state);
    }
    start_ping_window(state);
    mmosal_task_sleep(WINDOW_MS);
    struct mmping_stats stats {};
    mmping_stats(&stats);
    // stopping waits on a ping stuck without a peer, which stretches the window past 5 s
    mmping_stop();
    return {.received = stats.ping_recv_count,
            .total = stats.ping_total_count,
            .avg_ms = stats.ping_avg_time_ms};
}

void report_task(void *arg) {
    LinkState &state = *static_cast<LinkState *>(arg);
    uint32_t window_started_ms = mmosal_get_time_ms();
    static_cast<void>(uptime::load_pct_since(state.load_mark));
    for (;;) {
        const PingWindow ping = run_ping_window(state);
        const uint32_t now_ms = mmosal_get_time_ms();
        const uint32_t window_ms = now_ms - window_started_ms;
        window_started_ms = now_ms;
        print_window(state, window_ms == 0 ? 1 : window_ms, ping,
                     state.is_halow() ? sample_rates() : RateWindow{},
                     uptime::load_pct_since(state.load_mark));
        if (state.is_halow()) {
            print_datapath_stats();
        }
    }
}

bool start_flood_receiver(LinkState &state) {
    ip_addr_t local{};
    if (ipaddr_aton(state.local_addr.data(), &local) == 0) {
        return false;
    }
    const TcpipCoreLock lock;
    udp_pcb *const pcb = udp_new();
    // bound to the link's own address so each link's receiver only counts its own flood
    const bool bound = pcb != nullptr && udp_bind(pcb, &local, FLOOD_PORT) == ERR_OK;
    if (bound) {
        udp_recv(pcb, on_flood_packet, &state);
    }
    else if (pcb != nullptr) {
        udp_remove(pcb);
    }
    return bound;
}

} // namespace

void record_ping(Link link, std::optional<uint32_t> rtt_ms) {
    LinkState *const state = state_of(link);
    if (state == nullptr) {
        return;
    }
    state->pings_sent.fetch_add(1, std::memory_order_relaxed);
    if (rtt_ms.has_value()) {
        state->pings_acked.fetch_add(1, std::memory_order_relaxed);
        state->ping_rtt_total_ms.fetch_add(*rtt_ms, std::memory_order_relaxed);
    }
}

bool init(const Config &config) {
    LinkState *const state = state_of(config.link);
    if (state == nullptr || state->started || config.radio == nullptr) {
        std::printf("link test: bad link or already started\n");
        return false;
    }
    if (!copy_c_string(state->local_addr, config.local_ip) ||
        !copy_c_string(state->peer_addr, config.peer_ip)) {
        std::printf("link test: bad addresses\n");
        return false;
    }
    state->settings = config;
    state->started = true;
    if (!start_flood_receiver(*state)) {
        std::printf("link test: udp bind failed\n");
        return false;
    }
    if (mmosal_task_create(report_task, state, MMOSAL_TASK_PRI_LOW, TASK_STACK_WORDS,
                           "link_test") == nullptr) {
        std::printf("link test: report task create failed\n");
        return false;
    }
    // above the wifi flood, which spins on yield since its driver gives no backpressure
    const mmosal_task_priority flood_priority =
        state->is_halow() ? MMOSAL_TASK_PRI_NORM : MMOSAL_TASK_PRI_LOW;
    if (config.flood && mmosal_task_create(flood_task, state, flood_priority, TASK_STACK_WORDS,
                                           "flood") == nullptr) {
        std::printf("link test: flood task create failed\n");
        return false;
    }
    std::printf("link test %s: %s %s %s port %u", link_name(config.link), state->local_addr.data(),
                config.flood ? "flooding" : "receiving from", state->peer_addr.data(), FLOOD_PORT);
    if (config.flood && config.flood_rate_kbps != 0) {
        std::printf(" at %lu kbps", static_cast<unsigned long>(config.flood_rate_kbps));
    }
    std::printf(", %lu ms windows\n", static_cast<unsigned long>(WINDOW_MS));
    return true;
}

} // namespace mrover::link_test
