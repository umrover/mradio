#include "link_status.hpp"

#include <array>
#include <atomic>
#include <cstddef>

#include "CriticalSection.hpp"
#include "config.hpp"
#include "lwip/def.h"
#include "lwip/netif.h"
#include "stm32h7xx_hal.h"
#include "tcpip_lock.hpp"

namespace mrover::link_status {

namespace {

std::array<Status, LINK_COUNT> statuses;

Status &get_status(Link link) { return statuses[static_cast<std::size_t>(link)]; }

struct Tap {
    netif *interface = nullptr;
    netif_input_fn driver_input = nullptr;
    netif_linkoutput_fn driver_linkoutput = nullptr;
};

std::array<Tap, LINK_COUNT> taps;

Tap &get_tap(Link link) { return taps[static_cast<std::size_t>(link)]; }

std::optional<Link> tapped_link(const netif *interface) {
    for (std::size_t index = 0; index < taps.size(); ++index) {
        if (taps[index].interface == interface) {
            return static_cast<Link>(index);
        }
    }
    return std::nullopt;
}

// tap_netif installs this as the netif's input
err_t counted_input(pbuf *packet, netif *interface) {
    const std::optional<Link> link = tapped_link(interface);
    if (!link) {
        return ERR_IF;
    }
    const std::uint16_t length = packet->tot_len;
    const err_t result = get_tap(*link).driver_input(packet, interface);
    if (result == ERR_OK) {
        const CriticalSection lock;
        get_status(*link).rx_bytes += length;
    }
    return result;
}

// tap_netif installs this as the netif's linkoutput
err_t counted_linkoutput(netif *interface, pbuf *packet) {
    const std::optional<Link> link = tapped_link(interface);
    if (!link) {
        return ERR_IF;
    }
    const err_t result = get_tap(*link).driver_linkoutput(interface, packet);
    if (result == ERR_OK) {
        const CriticalSection lock;
        get_status(*link).tx_bytes += packet->tot_len;
    }
    return result;
}

void set_state(Status &status, State state) {
    if (status.state != state) {
        status.state = state;
        status.changed_ms = HAL_GetTick();
    }
}

} // namespace

void set_active(Link link, bool active) {
    const CriticalSection lock;
    Status &status = get_status(link);
    if (!active) {
        set_state(status, State::down);
    }
    else if (status.state == State::down) {
        set_state(status, State::associating);
    }
}

void set_up(Link link, bool up) {
    const CriticalSection lock;
    Status &status = get_status(link);
    if (status.state != State::down) {
        set_state(status, up ? State::up : State::associating);
    }
}

void record_heartbeats(Link link, std::uint32_t sent, std::uint32_t acked,
                       std::optional<std::uint32_t> rtt_ms) {
    const CriticalSection lock;
    Status &status = get_status(link);
    status.heartbeats_sent = sent;
    status.heartbeats_acked = acked;
    status.rtt_ms = rtt_ms;
}

void set_signal(Link link, std::optional<std::int32_t> rssi_dbm,
                std::optional<std::int32_t> noise_dbm) {
    const CriticalSection lock;
    Status &status = get_status(link);
    status.rssi_dbm = rssi_dbm;
    status.noise_dbm = noise_dbm;
}

void set_tx_stats(Link link, const TxStats &tx) {
    const CriticalSection lock;
    get_status(link).tx = tx;
}

Status get_snapshot(Link link) {
    const CriticalSection lock;
    return get_status(link);
}

void tap_netif(Link link, std::string_view local_ip) {
    const std::optional<std::uint32_t> address = config::parse_ipv4(local_ip);
    if (!address) {
        return;
    }
    Tap &link_tap = get_tap(link);
    const TcpipCoreLock lock;
    netif *interface = nullptr;
    NETIF_FOREACH(interface) {
        if (lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(interface))) == *address) {
            break;
        }
    }
    if (interface == nullptr) {
        return;
    }
    const std::optional<Link> previous_link = tapped_link(interface);
    if (interface->linkoutput == counted_linkoutput) {
        if (previous_link && *previous_link != link) {
            link_tap = get_tap(*previous_link);
            get_tap(*previous_link) = {};
        }
        return;
    }
    if (previous_link) {
        get_tap(*previous_link) = {};
    }
    link_tap = {.interface = interface,
                .driver_input = interface->input,
                .driver_linkoutput = interface->linkoutput};
    // fence to make sure tap lands first, not strictly needed
    std::atomic_signal_fence(std::memory_order_seq_cst);
    interface->input = counted_input;
    interface->linkoutput = counted_linkoutput;
}

} // namespace mrover::link_status
