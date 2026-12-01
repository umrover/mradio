#include "link_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "FreeRTOS.h"
#include "task.h"
#include "c_string.hpp"
#include "debug_knobs.hpp"
#include "cy_network_buffer.h"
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
constexpr uint32_t WINDOW_MS = 1000;
constexpr uint32_t PING_INTERVAL_MS = 1000;
constexpr uint32_t TASK_STACK_WORDS = 1024;
// a backward jump larger than this means the sender restarted and its ids began again at 0
constexpr int64_t REORDER_WINDOW = 64;
constexpr uint32_t MAX_RATES = 64;
constexpr std::size_t ADDRESS_CAPACITY = 16;
// the base relays its window lines so one laptop on the rover logs both ends
constexpr uint16_t RELAY_PORT = 5003;
constexpr std::size_t LINE_CAPACITY = 320;
constexpr std::size_t RELAY_QUEUE_LINES = 8;

struct LinkState {
    std::array<char, ADDRESS_CAPACITY> local_addr{};
    std::array<char, ADDRESS_CAPACITY> peer_addr{};
    Config settings{};
    bool started = false;
    // set once init finishes, so other links' tasks can relay over this one
    std::atomic<bool> ready{false};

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

// halow can be waited on, while a full wifi queue only shows as ERR_MEM, which sleeps the flood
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

std::atomic<uint32_t> ping_session_count{0};

void start_ping_window(const LinkState &state) {
    mmping_args args = MMPING_ARGS_DEFAULT;
    std::strncpy(args.ping_src, state.local_addr.data(), sizeof args.ping_src - 1);
    std::strncpy(args.ping_target, state.peer_addr.data(), sizeof args.ping_target - 1);
    args.ping_interval_ms = PING_INTERVAL_MS;
    args.ping_count = WINDOW_MS / PING_INTERVAL_MS;
    // odd while the session restarts, so a reader can skip stats caught mid restart
    ping_session_count.fetch_add(1, std::memory_order_acq_rel);
    static_cast<void>(mmping_start(&args));
    ping_session_count.fetch_add(1, std::memory_order_acq_rel);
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

using Line = std::array<char, LINE_CAPACITY>;

udp_pcb *relay_pcb = nullptr;
mmosal_queue *relayed_lines = nullptr;

// every link that is up carries a copy, so the rover hears the base while any one link holds
void relay_line(const Line &line) {
    if (relay_pcb == nullptr) {
        return;
    }
    const auto length = static_cast<u16_t>(std::strlen(line.data()));
    for (LinkState &link : links) {
        if (!link.ready.load() || !link.settings.radio->is_peer_up()) {
            continue;
        }
        ip_addr_t peer{};
        if (ipaddr_aton(link.peer_addr.data(), &peer) == 0) {
            continue;
        }
        const TcpipCoreLock lock;
        pbuf *const packet = pbuf_alloc(PBUF_TRANSPORT, length, PBUF_RAM);
        if (packet == nullptr) {
            continue;
        }
        std::memcpy(packet->payload, line.data(), length);
        static_cast<void>(udp_sendto(relay_pcb, packet, &peer, RELAY_PORT));
        pbuf_free(packet);
    }
}

// runs on the tcpip thread, which must not wait on the console, so a task prints the line
void on_relayed_line(void * /*arg*/, udp_pcb * /*pcb*/, pbuf *packet, const ip_addr_t * /*addr*/,
                     u16_t /*port*/) {
    Line line{};
    static_cast<void>(pbuf_copy_partial(packet, line.data(), static_cast<u16_t>(line.size() - 1), 0));
    pbuf_free(packet);
    static_cast<void>(mmosal_queue_push(relayed_lines, &line, 0));
}

std::optional<std::size_t> line_link_index(const Line &line) {
    for (std::size_t index = 0; index < LINK_COUNT; ++index) {
        std::array<char, 32> prefix{};
        std::snprintf(prefix.data(), prefix.size(), "link test %s ",
                      link_name(static_cast<Link>(index)));
        if (std::strncmp(line.data(), prefix.data(), std::strlen(prefix.data())) == 0) {
            return index;
        }
    }
    return std::nullopt;
}

void relay_print_task(void * /*arg*/) {
    std::array<Line, LINK_COUNT> last_printed{};
    Line line{};
    for (;;) {
        if (!mmosal_queue_pop(relayed_lines, &line, UINT32_MAX)) {
            continue;
        }
        const std::optional<std::size_t> index = line_link_index(line);
        if (!index) {
            continue;
        }
        // each copy of a window carries the same text, and the next window has a later t
        if (std::strcmp(line.data(), last_printed[*index].data()) == 0) {
            continue;
        }
        last_printed[*index] = line;
        std::printf("peer %s\n", line.data());
    }
}

bool start_relay(bool is_ap) {
    if (!is_ap) {
        relayed_lines = mmosal_queue_create(RELAY_QUEUE_LINES, sizeof(Line), "relay");
        if (relayed_lines == nullptr || mmosal_task_create(relay_print_task, nullptr,
                                                           MMOSAL_TASK_PRI_LOW, TASK_STACK_WORDS,
                                                           "relay") == nullptr) {
            return false;
        }
    }
    const TcpipCoreLock lock;
    relay_pcb = udp_new();
    if (relay_pcb == nullptr) {
        return false;
    }
    if (!is_ap) {
        if (udp_bind(relay_pcb, IP_ANY_TYPE, RELAY_PORT) != ERR_OK) {
            return false;
        }
        udp_recv(relay_pcb, on_relayed_line, nullptr);
    }
    return true;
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

    Line line{};
    std::snprintf(
        line.data(), line.size(),
        "link test %s %s: t=%lus tx %lu kbps rx %lu kbps pkts %lu lost %lu ooo %lu ping %lu/%lu "
        "avg %lu ms rssi %s rate %s att %lu ok %lu stall %lu err %lu cpu %lu%%",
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
    std::printf("%s\n", line.data());
    if (state.settings.is_ap) {
        relay_line(line);
    }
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

// morselib's TX pause sources, from mmdrv.h, with every other source counted together
constexpr uint16_t PAUSE_PKTMEM = 0x01;
constexpr uint16_t PAUSE_TRAFFIC_CTRL = 0x02;
constexpr std::array<uint16_t, 3> PAUSE_MASKS = {PAUSE_PKTMEM, PAUSE_TRAFFIC_CTRL,
                                                  static_cast<uint16_t>(~(PAUSE_PKTMEM | PAUSE_TRAFFIC_CTRL))};

struct PauseTally {
    uint32_t pauses = 0;
    uint32_t paused_ms = 0;
    uint32_t paused_since_ms = 0;
    bool paused = false;
};

// written from morselib inside a critical section, read by the report task inside another
std::array<PauseTally, PAUSE_MASKS.size()> pause_tallies{};

void print_pause_tallies() {
    std::array<PauseTally, PAUSE_MASKS.size()> window{};
    taskENTER_CRITICAL();
    const uint32_t now_ms = mmosal_get_time_ms();
    for (std::size_t i = 0; i < pause_tallies.size(); ++i) {
        PauseTally &tally = pause_tallies[i];
        if (tally.paused) {
            tally.paused_ms += now_ms - tally.paused_since_ms;
            tally.paused_since_ms = now_ms;
        }
        window[i] = tally;
        tally.pauses = 0;
        tally.paused_ms = 0;
    }
    taskEXIT_CRITICAL();
    std::printf("link test pause: pktmem %lu %lu ms traffic %lu %lu ms other %lu %lu ms\n",
                static_cast<unsigned long>(window[0].pauses), static_cast<unsigned long>(window[0].paused_ms),
                static_cast<unsigned long>(window[1].pauses), static_cast<unsigned long>(window[1].paused_ms),
                static_cast<unsigned long>(window[2].pauses), static_cast<unsigned long>(window[2].paused_ms));
}

// from mmhal_wlan.h, whose inline SDIO helpers mix enums in a way C++20 warns about
extern "C" enum mmwlan_tx_flow_control_state mmhal_wlan_pktmem_tx_flow_control_state(void);

// once a window from whichever report task gets there first, so a stuck radio cannot hide it
void print_memory_once_per_window() {
    static std::atomic<uint32_t> printed_at_ms{0};
    const uint32_t now_ms = mmosal_get_time_ms();
    uint32_t last_ms = printed_at_ms.load();
    if (now_ms - last_ms < WINDOW_MS / 2 || !printed_at_ms.compare_exchange_strong(last_ms, now_ms)) {
        return;
    }
    std::printf("link test mem: heap free %lu min %lu wifi tx held %lu halow tx %s\n",
                static_cast<unsigned long>(xPortGetFreeHeapSize()),
                static_cast<unsigned long>(xPortGetMinimumEverFreeHeapSize()),
                static_cast<unsigned long>(cy_wifi_tx_frames_held()),
                mmhal_wlan_pktmem_tx_flow_control_state() == MMWLAN_TX_PAUSED ? "paused" : "ready");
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
    // stopping waits on a ping stuck without a peer, which stretches the window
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
            print_pause_tallies();
            debug_knobs::apply_halow_rate_override();
        }
        print_memory_once_per_window();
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
    static std::atomic<bool> relay_started{false};
    if (!relay_started.exchange(true) && !start_relay(config.is_ap)) {
        std::printf("link test: relay setup failed\n");
        return false;
    }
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
    state->ready.store(true);
    return true;
}

uint32_t ping_sessions() { return ping_session_count.load(std::memory_order_acquire); }

} // namespace mrover::link_test

extern "C" void mradio_tx_pause_changed(uint16_t old_pause, uint16_t new_pause) {
    using mrover::link_test::PAUSE_MASKS;
    using mrover::link_test::pause_tallies;
    const uint32_t now_ms = mmosal_get_time_ms();
    for (std::size_t i = 0; i < PAUSE_MASKS.size(); ++i) {
        const bool was_paused = (old_pause & PAUSE_MASKS[i]) != 0;
        const bool is_paused = (new_pause & PAUSE_MASKS[i]) != 0;
        auto &tally = pause_tallies[i];
        if (is_paused && !was_paused) {
            ++tally.pauses;
            tally.paused_since_ms = now_ms;
        }
        else if (was_paused && !is_paused) {
            tally.paused_ms += now_ms - tally.paused_since_ms;
        }
        tally.paused = is_paused;
    }
}
