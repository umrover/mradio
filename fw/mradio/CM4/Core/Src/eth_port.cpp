#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#include "FreeRTOS.h"
#include "cmsis_os2.h"
#include "eth_bridge.hpp"
#include "main.h"
#include "stm32h7xx_hal.h"

extern "C" {
// main.c keeps these but no longer calls MX_ETH_Init, whose failure would halt the core
extern ETH_HandleTypeDef heth;
extern ETH_DMADescTypeDef DMARxDscrTab[ETH_RX_DESC_CNT];
extern ETH_DMADescTypeDef DMATxDscrTab[ETH_TX_DESC_CNT];
}

namespace mrover::eth_port {
namespace {

using eth_bridge::Frame;
using eth_bridge::PortState;

constexpr std::size_t FRAME_BUFFER_BYTES = eth_bridge::FRAME_BYTES;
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

using FrameBuffer = std::array<uint8_t, FRAME_BUFFER_BYTES>;

// the HAL refills a descriptor before the frame is copied out, so each descriptor gets two buffers
[[gnu::section(".eth_buffers")]] std::array<FrameBuffer, ETH_RX_DESC_CNT * 2> rx_buffers;
[[gnu::section(".eth_buffers")]] FrameBuffer tx_buffer;
size_t next_rx_buffer = 0;
uint16_t received_length = 0;
bool received_whole = false;

eth_bridge::MacAddress mac_address;
uint32_t phy_address = 0;
osSemaphoreId_t wake = nullptr;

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

// empty when MDIO fails, so one bad read leaves the link as it was
std::optional<bool> phy_link_up() {
    uint32_t status = 0;
    // the link bit latches low, so the first read clears an old drop
    if (!read_phy(PHY_BMSR, status) || !read_phy(PHY_BMSR, status)) {
        return std::nullopt;
    }
    return (status & BMSR_LINK) != 0 && (status & BMSR_AUTONEG_DONE) != 0;
}

PortState bring_link_up() {
    uint32_t status = 0;
    if (!read_phy(PHY_STS, status)) {
        return PortState::down;
    }
    const bool is_100_mbps = (status & STS_10_MBPS) == 0;
    const bool full_duplex = (status & STS_FULL_DUPLEX) != 0;
    ETH_MACConfigTypeDef mac_config{};
    HAL_ETH_GetMACConfig(&heth, &mac_config);
    mac_config.Speed = is_100_mbps ? ETH_SPEED_100M : ETH_SPEED_10M;
    mac_config.DuplexMode = full_duplex ? ETH_FULLDUPLEX_MODE : ETH_HALFDUPLEX_MODE;
    if (HAL_ETH_SetMACConfig(&heth, &mac_config) != HAL_OK || HAL_ETH_Start_IT(&heth) != HAL_OK) {
        return PortState::down;
    }
    if (is_100_mbps) {
        return full_duplex ? PortState::up_100_full : PortState::up_100_half;
    }
    return full_duplex ? PortState::up_10_full : PortState::up_10_half;
}

bool is_up(PortState state) { return state >= PortState::up_10_half; }

PortState sync_link_with_phy(PortState state) {
    const std::optional<bool> phy_up = phy_link_up();
    if (!phy_up || *phy_up == is_up(state)) {
        return state;
    }
    if (*phy_up) {
        return bring_link_up();
    }
    HAL_ETH_Stop_IT(&heth);
    return PortState::down;
}

void forward_received_frames() {
    bool forwarded = false;
    void *frame = nullptr;
    while (HAL_ETH_ReadData(&heth, &frame) == HAL_OK) {
        const void *const received = frame;
        frame = nullptr;
        if (received == nullptr || !received_whole) {
            continue;
        }
        Frame *const slot = eth_bridge::shared.for_cm7.reserve();
        if (slot == nullptr) {
            eth_bridge::shared.dropped_for_cm7.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        std::memcpy(slot->bytes.data(), received, received_length);
        slot->length = received_length;
        eth_bridge::shared.for_cm7.commit();
        forwarded = true;
    }
    if (forwarded) {
        eth_bridge::notify(eth_bridge::HSEM_FRAMES_FOR_CM7);
    }
}

void transmit(const Frame &frame) {
    if (frame.length == 0 || frame.length > tx_buffer.size()) {
        return;
    }
    std::memcpy(tx_buffer.data(), frame.bytes.data(), frame.length);
    ETH_BufferTypeDef buffer{};
    buffer.buffer = tx_buffer.data();
    buffer.len = frame.length;
    ETH_TxPacketConfigTypeDef tx_config{};
    tx_config.Attributes = ETH_TX_PACKETS_FEATURES_CRCPAD;
    tx_config.CRCPadCtrl = ETH_CRC_PAD_INSERT;
    tx_config.Length = frame.length;
    tx_config.TxBuffer = &buffer;
    // blocks until the DMA has read tx_buffer, so the next frame can reuse it
    static_cast<void>(HAL_ETH_Transmit(&heth, &tx_config, TX_TIMEOUT_MS));
}

// frames queued while the cable is out are dropped, so CM7 never waits on a dead port
void transmit_queued_frames(bool link_up) {
    while (const Frame *const frame = eth_bridge::shared.for_cm4.front()) {
        if (link_up) {
            transmit(*frame);
        }
        eth_bridge::shared.for_cm4.pop();
    }
}

[[noreturn]] void idle_forever() {
    for (;;) {
        osDelay(osWaitForever);
    }
}

} // namespace

[[noreturn]] void run() {
    mac_address = eth_bridge::shared.mac_address;
    reset_phy();
    if (!init_mac()) {
        eth_bridge::shared.port_state.store(PortState::no_rmii_clock);
        idle_forever();
    }
    if (!find_phy()) {
        eth_bridge::shared.port_state.store(PortState::no_phy);
        idle_forever();
    }
    wake = osSemaphoreNew(1, 0, nullptr);
    if (wake == nullptr) {
        Error_Handler();
    }
    eth_bridge::listen(eth_bridge::HSEM_FRAMES_FOR_CM4, HSEM2_IRQn);
    HAL_NVIC_SetPriority(ETH_IRQn, configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, 0);
    HAL_NVIC_EnableIRQ(ETH_IRQn);
    eth_bridge::shared.phy_address.store(phy_address);

    PortState state = PortState::down;
    eth_bridge::shared.port_state.store(state);
    uint32_t last_poll_ms = osKernelGetTickCount() - LINK_POLL_MS;
    for (;;) {
        static_cast<void>(osSemaphoreAcquire(wake, LINK_POLL_MS));
        if (is_up(state)) {
            forward_received_frames();
        }
        transmit_queued_frames(is_up(state));
        if (osKernelGetTickCount() - last_poll_ms >= LINK_POLL_MS) {
            last_poll_ms = osKernelGetTickCount();
            state = sync_link_with_phy(state);
            eth_bridge::shared.port_state.store(state);
        }
    }
}

} // namespace mrover::eth_port

extern "C" {

void eth_port_run(void) { mrover::eth_port::run(); }

void ETH_IRQHandler(void) { HAL_ETH_IRQHandler(&heth); }

void HSEM2_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

void HAL_HSEM_FreeCallback(uint32_t mask) {
    if (mrover::eth_bridge::take_notification(mrover::eth_bridge::HSEM_FRAMES_FOR_CM4, mask)) {
        osSemaphoreRelease(mrover::eth_port::wake);
    }
}

void HAL_ETH_RxCpltCallback(ETH_HandleTypeDef * /*handle*/) {
    osSemaphoreRelease(mrover::eth_port::wake);
}

// with every descriptor full the DMA stops raising receive interrupts until it is drained
void HAL_ETH_ErrorCallback(ETH_HandleTypeDef *handle) {
    if ((HAL_ETH_GetDMAError(handle) & ETH_DMACSR_RBU) != 0) {
        osSemaphoreRelease(mrover::eth_port::wake);
    }
}

void HAL_ETH_RxAllocateCallback(uint8_t **buffer) {
    using namespace mrover::eth_port;
    *buffer = rx_buffers[next_rx_buffer].data();
    next_rx_buffer = (next_rx_buffer + 1) % rx_buffers.size();
}

// a buffer holds a whole frame, so a frame spanning two is malformed and dropped
void HAL_ETH_RxLinkCallback(void **start, void **end, uint8_t *buffer, uint16_t length) {
    using namespace mrover::eth_port;
    if (*start == nullptr) {
        *start = buffer;
        received_length = length;
        received_whole = true;
    }
    else {
        received_whole = false;
    }
    *end = buffer;
}
}
