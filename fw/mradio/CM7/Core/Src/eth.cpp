#include "eth.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "FreeRTOS.h"
#include "cmsis_os2.h"
#include "lwip/etharp.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "main.h"
#include "stm32h7xx_hal.h"

extern "C" {
// main.c keeps these but no longer calls MX_ETH_Init, whose failure would halt the board
extern ETH_HandleTypeDef heth;
extern ETH_DMADescTypeDef DMARxDscrTab[ETH_RX_DESC_CNT];
extern ETH_DMADescTypeDef DMATxDscrTab[ETH_TX_DESC_CNT];
}

namespace mrover::eth {
namespace {

constexpr size_t FRAME_BUFFER_BYTES = 1536;
constexpr uint16_t MTU_BYTES = 1500;
constexpr uint32_t TX_TIMEOUT_MS = 20;
constexpr uint32_t LINK_POLL_MS = 500;
constexpr uint32_t PHY_RESET_HOLD_MS = 10;
constexpr uint32_t PHY_RESET_SETTLE_MS = 50;
constexpr uint32_t MDIO_ADDRESS_COUNT = 32;

constexpr uint32_t PHY_BMSR = 0x01;
constexpr uint32_t PHY_ID1 = 0x02;
constexpr uint32_t PHY_STS = 0x10;
constexpr uint32_t BMSR_LINK = 1U << 2;
constexpr uint32_t BMSR_AUTONEG_DONE = 1U << 5;
constexpr uint32_t STS_10_MBPS = 1U << 1;
constexpr uint32_t STS_FULL_DUPLEX = 1U << 2;
constexpr uint32_t TI_ID1 = 0x2000;

constexpr osThreadAttr_t ETH_TASK_ATTRIBUTES = {
    .name = "eth",
    .stack_size = 1024 * 4,
    .priority = osPriorityAboveNormal,
};

using FrameBuffer = std::array<uint8_t, FRAME_BUFFER_BYTES>;
using MacAddress = std::array<uint8_t, ETH_HWADDR_LEN>;

// in SRAM3, which the MPU leaves uncached so the DMA and CPU agree, see eth.ld
// frames are copied out at once, so the HAL refills descriptors in the order it drains them
[[gnu::section(".eth_buffers")]] std::array<FrameBuffer, ETH_RX_DESC_CNT * 2> rx_buffers;
[[gnu::section(".eth_buffers")]] FrameBuffer tx_buffer;
size_t next_rx_buffer = 0;

MacAddress mac_address;
netif eth_netif;
uint32_t phy_address = 0;
osSemaphoreId_t rx_ready = nullptr;

class TcpipCoreLock {
public:
    TcpipCoreLock() { LOCK_TCPIP_CORE(); }
    ~TcpipCoreLock() { UNLOCK_TCPIP_CORE(); }
    TcpipCoreLock(const TcpipCoreLock &) = delete;
    TcpipCoreLock &operator=(const TcpipCoreLock &) = delete;
};

// locally administered, from the chip's unique ID so boards on one switch differ
MacAddress make_mac_address() {
    const uint32_t uid = HAL_GetUIDw0() ^ HAL_GetUIDw1() ^ HAL_GetUIDw2();
    return {0x02,
            0x80,
            0xE1,
            static_cast<uint8_t>(uid >> 16),
            static_cast<uint8_t>(uid >> 8),
            static_cast<uint8_t>(uid)};
}

// no power sequencing, so re-reset the PHY once rails are up, PA4 high pulls ~RST low via Q301
void reset_phy() {
    LL_GPIO_SetOutputPin(ETH_RESET_GPIO_Port, ETH_RESET_Pin);
    osDelay(PHY_RESET_HOLD_MS);
    LL_GPIO_ResetOutputPin(ETH_RESET_GPIO_Port, ETH_RESET_Pin);
    osDelay(PHY_RESET_SETTLE_MS);
}

bool init_mac() {
    __HAL_RCC_D2SRAM3_CLK_ENABLE();
    heth.Instance = ETH;
    heth.Init.MACAddr = mac_address.data();
    heth.Init.MediaInterface = HAL_ETH_RMII_MODE;
    heth.Init.TxDesc = DMATxDscrTab;
    heth.Init.RxDesc = DMARxDscrTab;
    heth.Init.RxBuffLen = FRAME_BUFFER_BYTES;
    return HAL_ETH_Init(&heth) == HAL_OK;
}

bool read_phy(uint32_t reg, uint32_t &value) {
    return HAL_ETH_ReadPHYRegister(&heth, phy_address, reg, &value) == HAL_OK;
}

bool find_phy() {
    for (uint32_t address = 0; address < MDIO_ADDRESS_COUNT; ++address) {
        uint32_t id = 0;
        if (HAL_ETH_ReadPHYRegister(&heth, address, PHY_ID1, &id) == HAL_OK && id == TI_ID1) {
            phy_address = address;
            return true;
        }
    }
    return false;
}

bool phy_link_up() {
    uint32_t status = 0;
    // the link bit latches low, so the first read clears an old drop
    if (!read_phy(PHY_BMSR, status) || !read_phy(PHY_BMSR, status)) {
        return false;
    }
    return (status & BMSR_LINK) != 0 && (status & BMSR_AUTONEG_DONE) != 0;
}

bool bring_link_up() {
    uint32_t status = 0;
    if (!read_phy(PHY_STS, status)) {
        return false;
    }
    const bool is_100_mbps = (status & STS_10_MBPS) == 0;
    const bool full_duplex = (status & STS_FULL_DUPLEX) != 0;
    ETH_MACConfigTypeDef mac_config{};
    HAL_ETH_GetMACConfig(&heth, &mac_config);
    mac_config.Speed = is_100_mbps ? ETH_SPEED_100M : ETH_SPEED_10M;
    mac_config.DuplexMode = full_duplex ? ETH_FULLDUPLEX_MODE : ETH_HALFDUPLEX_MODE;
    if (HAL_ETH_SetMACConfig(&heth, &mac_config) != HAL_OK || HAL_ETH_Start_IT(&heth) != HAL_OK) {
        std::printf("eth: mac start failed\n");
        return false;
    }
    {
        const TcpipCoreLock lock;
        netif_set_link_up(&eth_netif);
    }
    std::printf("eth: link up %s %s duplex\n", is_100_mbps ? "100M" : "10M",
                full_duplex ? "full" : "half");
    return true;
}

void take_link_down() {
    {
        const TcpipCoreLock lock;
        netif_set_link_down(&eth_netif);
    }
    HAL_ETH_Stop_IT(&heth);
    std::printf("eth: link down\n");
}

bool sync_link_with_phy(bool link_up) {
    const bool phy_up = phy_link_up();
    if (phy_up == link_up) {
        return link_up;
    }
    if (phy_up) {
        return bring_link_up();
    }
    take_link_down();
    return false;
}

void receive_frames() {
    void *frame = nullptr;
    while (HAL_ETH_ReadData(&heth, &frame) == HAL_OK) {
        auto *const packet = static_cast<pbuf *>(frame);
        if (packet != nullptr && eth_netif.input(packet, &eth_netif) != ERR_OK) {
            pbuf_free(packet);
        }
        frame = nullptr;
    }
}

void eth_task(void *) {
    bool link_up = false;
    uint32_t last_poll_ms = osKernelGetTickCount() - LINK_POLL_MS;
    for (;;) {
        static_cast<void>(osSemaphoreAcquire(rx_ready, LINK_POLL_MS));
        if (link_up) {
            receive_frames();
        }
        if (osKernelGetTickCount() - last_poll_ms >= LINK_POLL_MS) {
            last_poll_ms = osKernelGetTickCount();
            link_up = sync_link_with_phy(link_up);
        }
    }
}

err_t transmit(netif * /*interface*/, pbuf *frame) {
    if (frame->tot_len > tx_buffer.size()) {
        return ERR_IF;
    }
    pbuf_copy_partial(frame, tx_buffer.data(), frame->tot_len, 0);
    ETH_BufferTypeDef buffer{};
    buffer.buffer = tx_buffer.data();
    buffer.len = frame->tot_len;
    ETH_TxPacketConfigTypeDef tx_config{};
    tx_config.Attributes = ETH_TX_PACKETS_FEATURES_CRCPAD;
    tx_config.CRCPadCtrl = ETH_CRC_PAD_INSERT;
    tx_config.Length = frame->tot_len;
    tx_config.TxBuffer = &buffer;
    // blocks until the DMA has read tx_buffer, so the next frame can reuse it
    return HAL_ETH_Transmit(&heth, &tx_config, TX_TIMEOUT_MS) == HAL_OK ? ERR_OK : ERR_IF;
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
    mac_address = make_mac_address();
    reset_phy();
    if (!init_mac()) {
        std::printf("eth: mac init failed, likely no RMII clock from the PHY\n");
        return false;
    }
    if (!find_phy()) {
        std::printf("eth: no PHY answered on MDIO\n");
        return false;
    }

    rx_ready = osSemaphoreNew(1, 0, nullptr);
    if (rx_ready == nullptr) {
        std::printf("eth: rx semaphore create failed\n");
        return false;
    }
    HAL_NVIC_SetPriority(ETH_IRQn, configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, 0);
    HAL_NVIC_EnableIRQ(ETH_IRQn);

    if (!add_netif(ip, mask)) {
        std::printf("eth: netif add failed\n");
        return false;
    }
    if (osThreadNew(eth_task, nullptr, &ETH_TASK_ATTRIBUTES) == nullptr) {
        std::printf("eth: task create failed\n");
        return false;
    }
    std::printf("eth: phy at %lu, mac %02x:%02x:%02x:%02x:%02x:%02x\n",
                static_cast<unsigned long>(phy_address), mac_address[0], mac_address[1],
                mac_address[2], mac_address[3], mac_address[4], mac_address[5]);
    return true;
}

netif &interface() { return eth_netif; }

std::string_view link_state() {
    if (!netif_is_link_up(&eth_netif)) {
        return "down";
    }
    const bool full_duplex = (ETH->MACCR & ETH_MACCR_DM) != 0;
    const bool is_100_mbps = (ETH->MACCR & ETH_MACCR_FES) != 0;
    if (is_100_mbps) {
        return full_duplex ? "100F" : "100H";
    }
    return full_duplex ? "10F" : "10H";
}

} // namespace mrover::eth

extern "C" {

void ETH_IRQHandler(void) { HAL_ETH_IRQHandler(&heth); }

void HAL_ETH_RxCpltCallback(ETH_HandleTypeDef * /*handle*/) {
    osSemaphoreRelease(mrover::eth::rx_ready);
}

void HAL_ETH_RxAllocateCallback(uint8_t **buffer) {
    using namespace mrover::eth;
    *buffer = rx_buffers[next_rx_buffer].data();
    next_rx_buffer = (next_rx_buffer + 1) % rx_buffers.size();
}

void HAL_ETH_RxLinkCallback(void **start, void **end, uint8_t *buffer, uint16_t length) {
    pbuf *const segment = pbuf_alloc(PBUF_RAW, length, PBUF_POOL);
    if (segment == nullptr) {
        // drops the frame, and the HAL skips its remaining segments since start is null
        if (*start != nullptr) {
            pbuf_free(static_cast<pbuf *>(*start));
        }
        *start = nullptr;
        *end = nullptr;
        return;
    }
    pbuf_take(segment, buffer, length);
    if (*start == nullptr) {
        *start = segment;
    }
    else {
        pbuf_cat(static_cast<pbuf *>(*start), segment);
    }
    *end = segment;
}
}
