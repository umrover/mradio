#include "eth.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "FreeRTOS.h"
#include "PacketHandler.hpp"
#include "RingBuffer.hpp"
#include "cmsis_os2.h"
#include "eth_bridge.hpp"
#include "lwip/etharp.h"
#include "lwip/pbuf.h"
#include "tcpip_lock.hpp"

namespace mrover::eth {
namespace {

using eth_bridge::PortState;

constexpr uint16_t MTU_BYTES = 1500;
constexpr uint32_t LINK_POLL_MS = 500;
// CM4 resets the PHY and probes MDIO first, which takes about 100 ms
constexpr uint32_t PORT_START_TIMEOUT_MS = 2000;
constexpr uint32_t PORT_START_POLL_MS = 10;

constexpr osThreadAttr_t ETH_TASK_ATTRIBUTES = {
    .name = "eth",
    .stack_size = 1024 * 4,
    .priority = osPriorityAboveNormal,
};

eth_bridge::MacAddress mac_address;
netif eth_netif;
osSemaphoreId_t frames_ready = nullptr;

bool is_up(PortState state) { return state >= PortState::up_10_half; }

PortState port_state() { return eth_bridge::shared.port_state.load(); }

PortState wait_for_port() {
    for (uint32_t waited_ms = 0; waited_ms < PORT_START_TIMEOUT_MS; waited_ms += PORT_START_POLL_MS) {
        if (const PortState state = port_state(); state != PortState::starting) {
            return state;
        }
        osDelay(PORT_START_POLL_MS);
    }
    return PortState::starting;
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

// ponytail: groups are unwrapped for lwIP here until the radio tunnel carries them whole
void receive_frames() {
    PacketHandler packet_handler;
    while (const BufferSlot *const slot = tx_ring_buf.front()) {
        if (slot->slot_type == SlotType::GROUPED_PACKET) {
            packet_handler.degroupPackets(slot->packet.data(), slot->len, input_frame);
        }
        else {
            input_frame(slot->packet.data(), slot->len);
        }
        tx_ring_buf.pop();
    }
}

bool sync_link_with_port(bool link_up) {
    const bool port_up = is_up(port_state());
    if (port_up == link_up) {
        return link_up;
    }
    {
        const TcpipCoreLock lock;
        if (port_up) {
            netif_set_link_up(&eth_netif);
        }
        else {
            netif_set_link_down(&eth_netif);
        }
    }
    if (port_up) {
        std::printf("eth: link up %s\n", link_state().data());
    }
    else {
        std::printf("eth: link down\n");
    }
    return port_up;
}

void eth_task(void *) {
    bool link_up = false;
    uint32_t last_poll_ms = osKernelGetTickCount() - LINK_POLL_MS;
    for (;;) {
        static_cast<void>(osSemaphoreAcquire(frames_ready, LINK_POLL_MS));
        receive_frames();
        if (osKernelGetTickCount() - last_poll_ms >= LINK_POLL_MS) {
            last_poll_ms = osKernelGetTickCount();
            link_up = sync_link_with_port(link_up);
        }
    }
}

// lwIP calls this only under the core lock, so this is the ring's one producer
err_t transmit(netif * /*interface*/, pbuf *packet) {
    BufferSlot *const buf_slot = rx_ring_buf.reserve();
    if (buf_slot == nullptr || packet->tot_len > buf_slot->packet.size()) {
        eth_bridge::shared.rx_ring_dropped.fetch_add(1, std::memory_order_relaxed);
        return ERR_MEM;
    }
    pbuf_copy_partial(packet, buf_slot->packet.data(), packet->tot_len, 0);
    buf_slot->len = packet->tot_len;
    buf_slot->slot_type = SlotType::SINGLE_FRAME;
    rx_ring_buf.push();
    eth_bridge::notify(eth_bridge::HSEM_RX_RING);
    return ERR_OK;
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

} // namespace

bool init(const ip4_addr_t &ip, const ip4_addr_t &mask) {
    mac_address = eth_bridge::shared.mac_address;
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
    eth_bridge::listen(eth_bridge::HSEM_TX_RING, HSEM1_IRQn);
    if (osThreadNew(eth_task, nullptr, &ETH_TASK_ATTRIBUTES) == nullptr) {
        std::printf("eth: task create failed\n");
        return false;
    }
    std::printf("eth: on CM4, phy at %lu, mac %02x:%02x:%02x:%02x:%02x:%02x\n",
                static_cast<unsigned long>(eth_bridge::shared.phy_address.load()), mac_address[0],
                mac_address[1], mac_address[2], mac_address[3], mac_address[4], mac_address[5]);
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

void HSEM1_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

void HAL_HSEM_FreeCallback(uint32_t mask) {
    if (mrover::eth_bridge::take_notification(mrover::eth_bridge::HSEM_TX_RING, mask)) {
        osSemaphoreRelease(mrover::eth::frames_ready);
    }
}
}
