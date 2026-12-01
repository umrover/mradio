#include "link_status.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>

#include "FreeRTOS.h"
#include "config.hpp"
#include "lwip/def.h"
#include "lwip/netif.h"
#include "stm32h7xx_hal.h"
#include "task.h"
#include "tcpip_lock.hpp"

namespace mrover::link_status {

namespace {

std::array<Snapshot, LINK_COUNT> links;

// the monitor tasks, the drivers and the tcpip thread all touch these
class CriticalSection {
public:
    CriticalSection() { taskENTER_CRITICAL(); }
    ~CriticalSection() { taskEXIT_CRITICAL(); }
    CriticalSection(const CriticalSection &) = delete;
    CriticalSection &operator=(const CriticalSection &) = delete;
};

Snapshot &entry(Link link) { return links[static_cast<std::size_t>(link)]; }

// an idle link sends a packet or two a second, too few for a shorter window to mean much
constexpr std::uint32_t LOSS_WINDOW_MS = 10000;

struct LossWindow {
    std::uint32_t started_ms = 0;
    std::uint64_t packets = 0;
    std::uint64_t failed = 0;
};

std::array<std::optional<LossWindow>, LINK_COUNT> loss_windows;

struct Tap {
    netif *interface = nullptr;
    netif_input_fn input = nullptr;
    netif_linkoutput_fn linkoutput = nullptr;
};

std::array<Tap, LINK_COUNT> taps;

std::optional<Link> tapped_link(const netif *interface) {
    for (std::size_t index = 0; index < taps.size(); ++index) {
        if (taps[index].interface == interface) {
            return static_cast<Link>(index);
        }
    }
    return std::nullopt;
}

err_t counted_input(pbuf *packet, netif *interface) {
    const std::optional<Link> link = tapped_link(interface);
    if (!link) {
        return ERR_IF;
    }
    const std::uint16_t length = packet->tot_len;
    const err_t result = taps[static_cast<std::size_t>(*link)].input(packet, interface);
    if (result == ERR_OK) {
        const CriticalSection lock;
        entry(*link).rx_bytes += length;
    }
    return result;
}

err_t counted_linkoutput(netif *interface, pbuf *packet) {
    const std::optional<Link> link = tapped_link(interface);
    if (!link) {
        return ERR_IF;
    }
    const err_t result = taps[static_cast<std::size_t>(*link)].linkoutput(interface, packet);
    if (result == ERR_OK) {
        const CriticalSection lock;
        entry(*link).tx_bytes += packet->tot_len;
    }
    return result;
}

void set_state(Snapshot &state, bool active, bool up) {
    if (state.active != active || state.up != up) {
        state.active = active;
        state.up = up;
        state.changed_ms = HAL_GetTick();
    }
}

} // namespace

void set_active(Link link, bool active) {
    const CriticalSection lock;
    Snapshot &state = entry(link);
    set_state(state, active, active && state.up);
}

void set_up(Link link, bool up) {
    const CriticalSection lock;
    Snapshot &state = entry(link);
    set_state(state, state.active, state.active && up);
}

void record_heartbeats(Link link, std::uint32_t sent, std::uint32_t acked,
                       std::optional<std::uint32_t> rtt_ms) {
    const CriticalSection lock;
    Snapshot &state = entry(link);
    state.heartbeats_sent = sent;
    state.heartbeats_acked = acked;
    state.rtt_ms = rtt_ms;
}

void set_signal(Link link, std::optional<std::int32_t> rssi_dbm,
                std::optional<std::int32_t> noise_dbm) {
    const CriticalSection lock;
    entry(link).rssi_dbm = rssi_dbm;
    entry(link).noise_dbm = noise_dbm;
}

void set_tx_stats(Link link, const TxStats &tx) {
    const std::uint32_t now_ms = HAL_GetTick();
    const CriticalSection lock;
    Snapshot &state = entry(link);
    state.tx = tx;
    std::optional<LossWindow> &window = loss_windows[static_cast<std::size_t>(link)];
    if (!tx.packets || !tx.failed) {
        window.reset();
        state.tx_loss_hundredths_pct.reset();
        return;
    }
    if (window && now_ms - window->started_ms < LOSS_WINDOW_MS) {
        return;
    }
    if (window) {
        const std::uint64_t sent = *tx.packets - window->packets;
        const std::uint64_t failed = std::min(*tx.failed - window->failed, sent);
        state.tx_loss_hundredths_pct =
            sent == 0 ? std::nullopt
                      : std::optional{static_cast<std::uint16_t>((failed * 10000 + sent / 2) / sent)};
    }
    window = LossWindow{.started_ms = now_ms, .packets = *tx.packets, .failed = *tx.failed};
}

Snapshot snapshot(Link link) {
    const CriticalSection lock;
    return entry(link);
}

std::string_view state_name(const Snapshot &link) {
    if (link.up) {
        return "up";
    }
    return link.active ? "associating" : "down";
}

void count_traffic(Link link, std::string_view local_ip) {
    const std::optional<std::uint32_t> address = config::parse_ipv4(local_ip);
    if (!address) {
        return;
    }
    Tap &tap = taps[static_cast<std::size_t>(link)];
    const TcpipCoreLock lock;
    netif *interface = nullptr;
    NETIF_FOREACH(interface) {
        if (lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(interface))) == *address) {
            break;
        }
    }
    if (interface == nullptr || interface->linkoutput == counted_linkoutput) {
        return;
    }
    tap = {.interface = interface, .input = interface->input, .linkoutput = interface->linkoutput};
    // the drivers call input outside the core lock, so the tap has to land first
    std::atomic_signal_fence(std::memory_order_seq_cst);
    interface->input = counted_input;
    interface->linkoutput = counted_linkoutput;
}

} // namespace mrover::link_status
