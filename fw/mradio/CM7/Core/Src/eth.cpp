#include "eth.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>

#include "PacketHandler.hpp"
#include "RingBuffer.hpp"
#include "cmsis_os2.h"
#include "cy_network_buffer.h"
#include "EthBridge.hpp"
#include "link_status.hpp"
#include "lwip/etharp.h"
#include "lwip/ip4.h"
#include "lwip/pbuf.h"
#include "lwip_hooks.h"
#include "mmwlan.h"
#include "mradio.hpp"
#include "tcpip_lock.hpp"
#include "wifi_radio.hpp"

// from mmhal_wlan.h, whose inline SDIO helpers mix enums in a way C++20 warns about
extern "C" enum mmwlan_tx_flow_control_state mmhal_wlan_pktmem_tx_flow_control_state(void);

namespace mrover::eth {
namespace {

constexpr uint16_t MTU_BYTES = 1500;
constexpr uint16_t ETH_HEADER_BYTES = 14;
constexpr uint32_t LINK_POLL_MS = 500;
// CM4 resets the PHY and probes MDIO first, which takes about 100 ms
constexpr uint32_t PORT_START_TIMEOUT_MS = 2000;
constexpr uint32_t PORT_START_POLL_MS = 10;
constexpr uint32_t STATS_PRINT_MS = 5000;
constexpr uint32_t BACKLOG_RETRY_MS = 1;

// IEEE 802 local experimental ethertype
constexpr uint16_t TUNNEL_ETHERTYPE = 0x88B5;
constexpr uint16_t TUNNEL_HEADER_BYTES = ETH_HEADER_BYTES + 1;
constexpr uint16_t HALOW_TUNNEL_MAX = 1530;
constexpr uint16_t WIFI_TUNNEL_MAX = 1565;
constexpr std::size_t REMOTE_MAC_SLOTS = 32;
constexpr uint32_t REMOTE_MAC_TTL_MS = 300000;
// below WHD's 16-frame queue, so heartbeats and ARP still while the tunnel saturates Wi-Fi
constexpr uint32_t TUNNEL_WIFI_FRAMES_MAX = 12;

// same priority as WHD
constexpr osThreadAttr_t ETH_TASK_ATTRIBUTES = {
    .name = "eth",
    .stack_size = 1024 * 4,
    .priority = static_cast<osPriority_t>(CY_WIFI_THREAD_PRIORITY),
};

struct RemoteMac {
    MacAddress mac{};
    uint32_t seen_ms = 0;
    bool used = false;
};

struct Peer {
    ip_addr_t address{};
    uint16_t max_bytes = 0;
    bool wifi = false;
};

struct Hop {
    netif *radio = nullptr;
    eth_addr mac{};
    uint16_t max_bytes = 0;
};

enum class SendResult : uint8_t { sent, no_link, backlogged, failed };

struct TunnelStats {
    std::atomic<uint32_t> sent{0};
    std::atomic<uint32_t> received{0};
    std::atomic<uint32_t> no_link{0};
    std::atomic<uint32_t> failed{0};
    std::atomic<uint32_t> backlogged{0};
};

MacAddress mac_address;
netif eth_netif;
osSemaphoreId_t frames_ready = nullptr;

// stop tunnel frames from going through until eth_netif is up
// this is because halow starts first
bool tunnel_open = false;
std::optional<ip_addr_t> halow_peer;
std::optional<ip_addr_t> wifi_peer;
TunnelStats tunnel_stats;
// only touched under the core lock
std::array<RemoteMac, REMOTE_MAC_SLOTS> remote_macs;
BufferSlot tunnel_rx_slot;
PortRuleCache port_rules_cache;

bool is_up(PortState state) { return state >= PortState::up_10_half; }

PortState port_state() { return read_from_cm4(shared.port_state); }

PortState wait_for_port() {
    for (uint32_t waited_ms = 0; waited_ms < PORT_START_TIMEOUT_MS;
         waited_ms += PORT_START_POLL_MS) {
        if (const PortState state = port_state(); state != PortState::starting) {
            return state;
        }
        osDelay(PORT_START_POLL_MS);
    }
    return PortState::starting;
}

bool is_multicast(const uint8_t *frame) { return (frame[0] & 1) != 0; }

bool is_ours(const uint8_t *frame) {
    return std::memcmp(frame, mac_address.data(), mac_address.size()) == 0;
}

bool for_lwip(const uint8_t *frame) { return is_ours(frame) || is_multicast(frame); }

std::optional<ip_addr_t> parse_peer(Link link) {
    const std::string_view text = peer_ip(link);
    ip_addr_t address{};
    if (text.empty() || ipaddr_aton(text.data(), &address) == 0) {
        return std::nullopt;
    }
    return address;
}

bool link_up(Link link) { return link_status::snapshot(link).up; }

std::optional<Peer> choose_peer() {
    if (wifi_peer && (link_up(Link::wifi_2_4) || link_up(Link::wifi_5))) {
        return Peer{.address = *wifi_peer, .max_bytes = WIFI_TUNNEL_MAX, .wifi = true};
    }
    if (halow_peer && link_up(Link::halow)) {
        return Peer{.address = *halow_peer, .max_bytes = HALOW_TUNNEL_MAX, .wifi = false};
    }
    return std::nullopt;
}

std::optional<eth_addr> arp_mac(netif *radio, const ip_addr_t &address) {
    eth_addr *mac = nullptr;
    const ip4_addr_t *found = nullptr;
    if (etharp_find_addr(radio, ip_2_ip4(&address), &mac, &found) < 0) {
        return std::nullopt;
    }
    return *mac;
}

bool from_peer(netif *radio, const uint8_t *source) {
    for (const std::optional<ip_addr_t> &peer : {halow_peer, wifi_peer}) {
        if (!peer) {
            continue;
        }
        const std::optional<eth_addr> mac = arp_mac(radio, *peer);
        if (mac && std::memcmp(mac->addr, source, ETH_HWADDR_LEN) == 0) {
            return true;
        }
    }
    return false;
}

void learn_remote(const uint8_t *source) {
    if (is_multicast(source)) {
        return;
    }
    const uint32_t now_ms = HAL_GetTick();
    RemoteMac *oldest = &remote_macs.front();
    for (RemoteMac &entry : remote_macs) {
        if (entry.used && std::memcmp(entry.mac.data(), source, entry.mac.size()) == 0) {
            entry.seen_ms = now_ms;
            return;
        }
        if (!entry.used || (oldest->used && now_ms - entry.seen_ms > now_ms - oldest->seen_ms)) {
            oldest = &entry;
        }
    }
    std::memcpy(oldest->mac.data(), source, oldest->mac.size());
    oldest->seen_ms = now_ms;
    oldest->used = true;
}

bool is_remote(const uint8_t *destination) {
    const uint32_t now_ms = HAL_GetTick();
    for (const RemoteMac &entry : remote_macs) {
        if (entry.used && now_ms - entry.seen_ms <= REMOTE_MAC_TTL_MS &&
            std::memcmp(entry.mac.data(), destination, entry.mac.size()) == 0) {
            return true;
        }
    }
    return false;
}

bool radio_backlogged(const Peer &peer) {
    if (peer.wifi) {
        return cy_wifi_tx_frames_held() >= TUNNEL_WIFI_FRAMES_MAX;
    }
    return mmhal_wlan_pktmem_tx_flow_control_state() == MMWLAN_TX_PAUSED;
}

struct Route {
    std::optional<Hop> hop;
    SendResult refusal = SendResult::sent;
};

Route refuse(SendResult refusal) {
    if (refusal == SendResult::no_link) {
        tunnel_stats.no_link.fetch_add(1, std::memory_order_relaxed);
    }
    return {.hop = std::nullopt, .refusal = refusal};
}

Route route_to_peer(const std::optional<Peer> &peer) {
    if (!peer) {
        return refuse(SendResult::no_link);
    }
    if (radio_backlogged(*peer)) {
        return refuse(SendResult::backlogged);
    }
    netif *const radio = ip4_route(ip_2_ip4(&peer->address));
    if (radio == nullptr || !ip4_addr_net_eq(ip_2_ip4(&peer->address), netif_ip4_addr(radio),
                                             netif_ip4_netmask(radio))) {
        return refuse(SendResult::no_link);
    }
    // the heartbeats resolve and refresh the peer's entry, so a miss means the link is not really
    // up
    const std::optional<eth_addr> mac = arp_mac(radio, peer->address);
    if (!mac) {
        return refuse(SendResult::no_link);
    }
    return {.hop = Hop{.radio = radio, .mac = *mac, .max_bytes = peer->max_bytes}};
}

Route route_to_peer() {
    const std::optional<Peer> peer = choose_peer();
    return route_to_peer(peer);
}

void write_tunnel_header(uint8_t *out, const Hop &hop, SlotType slot_type) {
    std::memcpy(out, hop.mac.addr, ETH_HWADDR_LEN);
    std::memcpy(out + ETH_HWADDR_LEN, hop.radio->hwaddr, ETH_HWADDR_LEN);
    out[12] = static_cast<uint8_t>(TUNNEL_ETHERTYPE >> 8);
    out[13] = static_cast<uint8_t>(TUNNEL_ETHERTYPE & 0xFF);
    out[14] = static_cast<uint8_t>(slot_type);
}

// frees packet, which starts with the tunnel header
SendResult send_via(const Hop &hop, pbuf *packet) {
    if (packet->tot_len - ETH_HEADER_BYTES > hop.max_bytes) {
        pbuf_free(packet);
        tunnel_stats.failed.fetch_add(1, std::memory_order_relaxed);
        return SendResult::failed;
    }
    const err_t result = hop.radio->linkoutput(hop.radio, packet);
    pbuf_free(packet);
    if (result == ERR_MEM) {
        return SendResult::backlogged;
    }
    (result == ERR_OK ? tunnel_stats.sent : tunnel_stats.failed)
        .fetch_add(1, std::memory_order_relaxed);
    return result == ERR_OK ? SendResult::sent : SendResult::failed;
}

// caller holds the core lock, and fill writes exactly length bytes
template <typename Fill>
SendResult send_to_peer(SlotType slot_type, uint16_t length, Fill &&fill) {
    const Route route = route_to_peer();
    if (!route.hop) {
        return route.refusal;
    }
    pbuf *const packet =
        pbuf_alloc(PBUF_RAW_TX, static_cast<u16_t>(TUNNEL_HEADER_BYTES + length), PBUF_RAM);
    if (packet == nullptr) {
        tunnel_stats.failed.fetch_add(1, std::memory_order_relaxed);
        return SendResult::failed;
    }
    auto *const bytes = static_cast<uint8_t *>(packet->payload);
    write_tunnel_header(bytes, *route.hop, slot_type);
    fill(bytes + TUNNEL_HEADER_BYTES);
    return send_via(*route.hop, packet);
}

// caller holds the core lock, and bytes go by reference since both radio drivers copy them before
// linkoutput returns
SendResult send_bytes_to_peer(SlotType slot_type, TunnelLink link, const uint8_t *bytes, uint16_t length) {
    Peer peer;
    if (link == TunnelLink::wifi) {
        peer = Peer{.address = *wifi_peer, .max_bytes = WIFI_TUNNEL_MAX, .wifi = true};
    }
    else {
        peer = Peer{.address = *halow_peer, .max_bytes = HALOW_TUNNEL_MAX, .wifi = false};
    }
    const Route route = route_to_peer(peer);
    if (!route.hop) {
        return route.refusal;
    }
    pbuf *const header = pbuf_alloc(PBUF_RAW_TX, TUNNEL_HEADER_BYTES, PBUF_RAM);
    pbuf *const body = pbuf_alloc(PBUF_RAW, length, PBUF_REF);
    if (header == nullptr || body == nullptr) {
        if (header != nullptr) {
            pbuf_free(header);
        }
        if (body != nullptr) {
            pbuf_free(body);
        }
        tunnel_stats.failed.fetch_add(1, std::memory_order_relaxed);
        return SendResult::failed;
    }
    write_tunnel_header(static_cast<uint8_t *>(header->payload), *route.hop, slot_type);
    body->payload = const_cast<uint8_t *>(bytes);
    pbuf_cat(header, body);
    return send_via(*route.hop, header);
}

void input_frame(const uint8_t *bytes, uint16_t length) {
    pbuf *const packet = pbuf_alloc(PBUF_RAW, length, PBUF_POOL);
    if (packet == nullptr) {
        return;
    }
    pbuf_take(packet, bytes, length);
    if (eth_netif.input(packet, &eth_netif) != ERR_OK) {
        pbuf_free(packet);
    }
}

// set once the front slot reached lwIP, so a retry after backpressure only resends the tunnel copy
std::array<bool, NUM_PACKET_PRIORITIES> front_delivered{};

// true when the radio pushed back, leaving the rest in the ring for CM4 to drop at the port
bool receive_frames() {
    PacketHandler packet_handler;
    while (true) {
        bool popped = false;
        bool backlogged = false;
        for (std::size_t i = NUM_PACKET_PRIORITIES; i-- > 0;) {
            const auto priority = static_cast<PacketPriority>(i);
            if (tx_ring(priority).pop([&](const BufferSlot &slot) {
                    bool tunnel = false;
                    TunnelLink link = TunnelLink::halow;
                    const auto handle = [&tunnel, &link, i](const uint8_t *frame, uint16_t length) {
                        if (length < ETH_HEADER_BYTES) {
                            return;
                        }
                        if (!front_delivered[i] && for_lwip(frame)) {
                            input_frame(frame, length);
                        }
                        if (!is_ours(frame)) {
                            link = port_rules_cache.classify(frame, length).link;
                        }
                        tunnel = tunnel || !is_ours(frame);
                    };
                    if (slot.slot_type == SlotType::GROUPED_PACKET) {
                        packet_handler.degroupPackets(slot.packet.data(), slot.len, handle);
                    }
                    else {
                        handle(slot.packet.data(), slot.len);
                    }
                    front_delivered[i] = true;
                    if (tunnel) {
                        const TcpipCoreLock lock;
                        const SendResult result =
                            send_bytes_to_peer(slot.slot_type, link, slot.packet.data(), slot.len);
                        if (result == SendResult::backlogged) {
                            tunnel_stats.backlogged.fetch_add(1, std::memory_order_relaxed);
                            backlogged = true;
                            return false;
                        }
                    }
                    front_delivered[i] = false;
                    return true;
                })) {
                popped = true;
                break;
            }
            if (backlogged) {
                return true;
            }
        }
        if (!popped) {
            return false;
        }
    }
}

// lwIP frees packet unless this returns ERR_OK
err_t on_tunnel_frame(pbuf *packet, netif *radio) {
    std::array<uint8_t, TUNNEL_HEADER_BYTES> header{};
    if (!tunnel_open || radio == &eth_netif ||
        pbuf_copy_partial(packet, header.data(), header.size(), 0) != header.size() ||
        ((header[12] << 8) | header[13]) != TUNNEL_ETHERTYPE) {
        return ERR_VAL;
    }
    const uint8_t slot_type = header[14];
    if (!from_peer(radio, header.data() + ETH_HWADDR_LEN) ||
        packet->tot_len < TUNNEL_HEADER_BYTES + ETH_HEADER_BYTES ||
        packet->tot_len > TUNNEL_HEADER_BYTES + MTU ||
        slot_type > static_cast<uint8_t>(SlotType::GROUPED_PACKET)) {
        tunnel_stats.failed.fetch_add(1, std::memory_order_relaxed);
        pbuf_free(packet);
        return ERR_OK;
    }
    tunnel_rx_slot.slot_type = static_cast<SlotType>(slot_type);
    tunnel_rx_slot.len = static_cast<uint16_t>(packet->tot_len - TUNNEL_HEADER_BYTES);
    pbuf_copy_partial(packet, tunnel_rx_slot.packet.data(), tunnel_rx_slot.len, TUNNEL_HEADER_BYTES);
    pbuf_free(packet);
    tunnel_stats.received.fetch_add(1, std::memory_order_relaxed);

    bool to_port = false;
    std::optional<PacketPriority> port_priority;
    const auto handle = [&to_port, &port_priority](const uint8_t *frame, uint16_t length) {
        if (length < ETH_HEADER_BYTES) {
            return;
        }
        learn_remote(frame + ETH_HWADDR_LEN);
        if (for_lwip(frame)) {
            input_frame(frame, length);
        }
        if (!is_ours(frame)) {
            to_port = true;
            if (!port_priority) {
                port_priority = port_rules_cache.classify(frame, length).priority;
            }
        }
    };
    if (tunnel_rx_slot.slot_type == SlotType::GROUPED_PACKET) {
        PacketHandler packet_handler;
        packet_handler.degroupPackets(tunnel_rx_slot.packet.data(), tunnel_rx_slot.len, handle);
    }
    else {
        handle(tunnel_rx_slot.packet.data(), tunnel_rx_slot.len);
    }
    if (to_port && port_priority) {
        rx_ring(*port_priority)
            .push(tunnel_rx_slot.packet.data(), tunnel_rx_slot.len, tunnel_rx_slot.slot_type);
    }
    return ERR_OK;
}

// the bridge reaches hosts through the tunnel even with the cable out
bool sync_link(bool link_up) {
    const bool port_up = is_up(port_state());
    const bool bridge_up = port_up || choose_peer().has_value();
    if (bridge_up == link_up) {
        return link_up;
    }
    {
        const TcpipCoreLock lock;
        if (bridge_up) {
            netif_set_link_up(&eth_netif);
        }
        else {
            netif_set_link_down(&eth_netif);
        }
    }
    if (bridge_up) {
        std::printf("eth: link up, port %s\n", link_state().data());
    }
    else {
        std::printf("eth: link down\n");
    }
    return bridge_up;
}

void print_tunnel_stats() {
    static std::array<uint32_t, 5> printed{};
    const std::array<uint32_t, 5> now{tunnel_stats.sent.load(), tunnel_stats.received.load(),
                                      tunnel_stats.no_link.load(), tunnel_stats.failed.load(),
                                      tunnel_stats.backlogged.load()};
    if (now == printed) {
        return;
    }
    printed = now;
    std::printf(
        "eth: tunnel sent %lu received %lu no link %lu failed %lu backlogged %lu, cm4 %lu%%\n",
        static_cast<unsigned long>(now[0]), static_cast<unsigned long>(now[1]),
        static_cast<unsigned long>(now[2]), static_cast<unsigned long>(now[3]),
        static_cast<unsigned long>(now[4]),
        static_cast<unsigned long>(read_from_cm4(shared.cm4_load_pct)));
}

void eth_task(void *) {
    bool link_up = false;
    bool backlogged = false;
    uint32_t last_poll_ms = osKernelGetTickCount() - LINK_POLL_MS;
    uint32_t last_print_ms = osKernelGetTickCount();
    for (;;) {
        static_cast<void>(
            osSemaphoreAcquire(frames_ready, backlogged ? BACKLOG_RETRY_MS : LINK_POLL_MS));
        backlogged = receive_frames();
        const uint32_t now_ms = osKernelGetTickCount();
        if (now_ms - last_poll_ms >= LINK_POLL_MS) {
            last_poll_ms = now_ms;
            link_up = sync_link(link_up);
        }
        if (now_ms - last_print_ms >= STATS_PRINT_MS) {
            last_print_ms = now_ms;
            print_tunnel_stats();
            print_sdio_probe();
        }
    }
}

// lwIP calls this only under the core lock
err_t transmit(netif * /*interface*/, pbuf *packet) {
    if (packet->tot_len < ETH_HEADER_BYTES || packet->tot_len > MTU) {
        count_drop(
            shared.rx_ring_dropped[static_cast<std::size_t>(PacketPriority::HIGH)]);
        return ERR_MEM;
    }
    std::array<uint8_t, ETH_HWADDR_LEN> destination{};
    pbuf_copy_partial(packet, destination.data(), destination.size(), 0);
    const bool multicast = is_multicast(destination.data());
    const bool remote = !multicast && is_remote(destination.data());
    if (multicast || remote) {
        static_cast<void>(
            send_to_peer(SlotType::SINGLE_FRAME, packet->tot_len, [packet](uint8_t *out) {
                pbuf_copy_partial(packet, out, packet->tot_len, 0);
            }));
    }
    if (remote) {
        return ERR_OK;
    }
    
    std::array<uint8_t, 82> header{};
    const uint16_t header_len =
        static_cast<uint16_t>(std::min<std::size_t>(packet->tot_len, header.size()));
    pbuf_copy_partial(packet, header.data(), header_len, 0);
    const PacketPriority priority = port_rules_cache.classify(header.data(), header_len).priority;
    const bool pushed = rx_ring(priority).push(
        packet->tot_len, SlotType::SINGLE_FRAME,
        [packet](uint8_t *out) { pbuf_copy_partial(packet, out, packet->tot_len, 0); });
    return pushed ? ERR_OK : ERR_MEM;
}

err_t init_netif(netif *interface) {
    interface->name[0] = 'e';
    interface->name[1] = 't';
    interface->output = etharp_output;
    interface->linkoutput = transmit;
    interface->mtu = MTU_BYTES;
    interface->hwaddr_len = ETH_HWADDR_LEN;
    std::memcpy(interface->hwaddr, mac_address.data(), ETH_HWADDR_LEN);
    interface->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    return ERR_OK;
}

bool add_netif(const ip4_addr_t &ip, const ip4_addr_t &mask) {
    const TcpipCoreLock lock;
    if (netif_add(&eth_netif, &ip, &mask, IP4_ADDR_ANY4, nullptr, init_netif, tcpip_input) ==
        nullptr) {
        return false;
    }
    netif_set_up(&eth_netif);
    return true;
}

void open_tunnel() {
    const TcpipCoreLock lock;
    halow_peer = parse_peer(Link::halow);
    for (const Link link : {Link::wifi_5, Link::wifi_2_4}) {
        if (const std::optional<ip_addr_t> peer = parse_peer(link)) {
            wifi_peer = peer;
        }
    }
    tunnel_open = true;
}

} // namespace

bool init(const ip4_addr_t &ip, const ip4_addr_t &mask) {
    mac_address = shared.mac_address;
    switch (wait_for_port()) {
    case PortState::starting:
        std::printf("eth: CM4 never brought the port up\n");
        return false;
    case PortState::no_rmii_clock:
        std::printf("eth: mac init failed, likely no RMII clock from the PHY\n");
        return false;
    case PortState::no_phy:
        std::printf("eth: no PHY answered on MDIO\n");
        return false;
    default:
        break;
    }

    frames_ready = osSemaphoreNew(1, 0, nullptr);
    if (frames_ready == nullptr) {
        std::printf("eth: rx semaphore create failed\n");
        return false;
    }
    if (!add_netif(ip, mask)) {
        std::printf("eth: netif add failed\n");
        return false;
    }
    open_tunnel();
    listen(HSEM_TX_RING, HSEM1_IRQn);
    if (osThreadNew(eth_task, nullptr, &ETH_TASK_ATTRIBUTES) == nullptr) {
        std::printf("eth: task create failed\n");
        return false;
    }
    std::printf(
        "eth: on CM4, phy at %lu, mac %02x:%02x:%02x:%02x:%02x:%02x\n",
        static_cast<unsigned long>(read_from_cm4(shared.phy_address)),
        mac_address[0], mac_address[1], mac_address[2], mac_address[3], mac_address[4],
        mac_address[5]);
    return true;
}

netif &interface() { return eth_netif; }

std::string_view link_state() {
    switch (port_state()) {
    case PortState::up_10_half:
        return "10H";
    case PortState::up_10_full:
        return "10F";
    case PortState::up_100_half:
        return "100H";
    case PortState::up_100_full:
        return "100F";
    default:
        return "down";
    }
}

} // namespace mrover::eth

extern "C" {

err_t mradio_tunnel_input(pbuf *packet, netif *radio) {
    return mrover::eth::on_tunnel_frame(packet, radio);
}

void HSEM1_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

void cy_wifi_tx_frame_released(void) {
    if (mrover::eth::frames_ready != nullptr) {
        osSemaphoreRelease(mrover::eth::frames_ready);
    }
}

void HAL_HSEM_FreeCallback(uint32_t mask) {
    if (mrover::take_notification(mrover::HSEM_TX_RING, mask)) {
        osSemaphoreRelease(mrover::eth::frames_ready);
    }
}
}
