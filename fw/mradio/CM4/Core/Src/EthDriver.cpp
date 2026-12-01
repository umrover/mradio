#include "EthDriver.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>

#include "FreeRTOS.h"
#include "RingBuffer.hpp"
#include "PacketInfo.hpp"
#include "main.h"

// global ethernet dma descriptors, main.c keeps them but no longer calls MX_ETH_Init, whose failure would halt the core
extern "C" {
extern ETH_DMADescTypeDef DMARxDscrTab[ETH_RX_DESC_CNT];
extern ETH_DMADescTypeDef DMATxDscrTab[ETH_TX_DESC_CNT];
}

// rx buffer pool
#define ETH_RX_BUFFER_SIZE 1536U
// the HAL refills a descriptor with the next buffer before the frame is copied out, so the pool keeps spares
#define ETH_RX_BUFFER_CNT (ETH_RX_DESC_CNT + 4)

namespace {

constexpr uint32_t TX_TIMEOUT_MS = 20;
constexpr uint32_t LINK_POLL_MS = 500;
constexpr uint32_t DEADLINE_POLL_MS = 1;
// frames read before the frames heading out get a turn, so a receive burst cannot starve them
constexpr uint32_t RX_FRAMES_PER_TURN = 8;
constexpr uint32_t LOAD_WINDOW_MS = 1000;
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

constexpr uint32_t DMA_BURST_BYTES = 16;
constexpr uint32_t DMA_POLLS_MAX = 100000;

struct alignas(32) FrameBuffer {
    std::array<uint8_t, ETH_RX_BUFFER_SIZE> bytes;
};

[[gnu::section(".Rx_PoolSection")]] std::array<FrameBuffer, ETH_RX_BUFFER_CNT> rx_pool;
volatile uint32_t rx_pool_alloc_idx = 0;
uint16_t received_length = 0;
bool received_whole = false;

// TIM7, the HAL timebase, counts microseconds within each tick and keeps running while the core sleeps
uint64_t nowUs() {
    uint32_t tick = 0;
    uint32_t within_tick_us = 0;
    do {
        tick = HAL_GetTick();
        within_tick_us = TIM7->CNT;
        // the counter wrapped but the tick is not counted yet, as when FreeRTOS masks it
        if ((TIM7->SR & TIM_SR_UIF) != 0U) {
            within_tick_us = TIM7->CNT + TIM7->ARR + 1U;
        }
    } while (tick != HAL_GetTick());
    return static_cast<uint64_t>(tick) * 1000U + within_tick_us;
}

bool isUp(mrover::eth_bridge::PortState state) { return state >= mrover::eth_bridge::PortState::up_10_half; }

} // namespace

namespace mrover {
    using eth_bridge::PortState;

    // DMA2 stream 0, memory to memory in 16-byte bursts, since CM7 drives SPI on DMA1
    void eth_bridge::copy_to_ring(uint8_t* slot, const uint8_t* source, uint16_t length) {
        DMA_Stream_TypeDef* const stream = DMA2_Stream0;
        const uint32_t bursts = (length + DMA_BURST_BYTES - 1) / DMA_BURST_BYTES;
        stream->CR &= ~DMA_SxCR_EN;
        while ((stream->CR & DMA_SxCR_EN) != 0) {
        }
        DMA2->LIFCR = DMA_LIFCR_CTCIF0 | DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTEIF0 | DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CFEIF0;
        stream->PAR = reinterpret_cast<uint32_t>(source);
        stream->M0AR = reinterpret_cast<uint32_t>(slot);
        stream->NDTR = bursts * DMA_BURST_BYTES / sizeof(uint32_t);
        stream->FCR = DMA_SxFCR_DMDIS | DMA_SxFCR_FTH;
        stream->CR = DMA_SxCR_DIR_1 | DMA_SxCR_PINC | DMA_SxCR_MINC | DMA_SxCR_PSIZE_1 | DMA_SxCR_MSIZE_1 |
                     DMA_SxCR_PBURST_0 | DMA_SxCR_MBURST_0 | DMA_SxCR_PL_1 | DMA_SxCR_EN;
        for (uint32_t poll = 0; poll < DMA_POLLS_MAX; ++poll) {
            const uint32_t status = DMA2->LISR;
            if ((status & DMA_LISR_TCIF0) != 0) {
                return;
            }
            if ((status & (DMA_LISR_TEIF0 | DMA_LISR_DMEIF0)) != 0) {
                break;
            }
        }
        stream->CR &= ~DMA_SxCR_EN;
        std::memcpy(slot, source, length);
    }

    // signal incoming packet
    void EthDriver::notifyRxFromISR() {
        if (rx_semaphore != nullptr) {
            osSemaphoreRelease(rx_semaphore);
        }
    }

    bool EthDriver::isLinkUp() const { return isUp(port_state); }

    // no power sequencing, so re-reset the PHY once rails are up, PA4 high pulls ~RST low via Q301
    void EthDriver::resetPhy() {
        LL_GPIO_SetOutputPin(ETH_RESET_GPIO_Port, ETH_RESET_Pin);
        osDelay(PHY_RESET_HOLD_MS);
        LL_GPIO_ResetOutputPin(ETH_RESET_GPIO_Port, ETH_RESET_Pin);
        osDelay(PHY_RESET_SETTLE_MS);
    }

    bool EthDriver::initMac() {
        __HAL_RCC_D2SRAM3_CLK_ENABLE();
        heth.Instance = ETH;
        heth.Init.MACAddr = mac_address.data();
        heth.Init.MediaInterface = HAL_ETH_RMII_MODE;
        heth.Init.TxDesc = DMATxDscrTab;
        heth.Init.RxDesc = DMARxDscrTab;
        heth.Init.RxBuffLen = ETH_RX_BUFFER_SIZE;
        if (HAL_ETH_Init(&heth) != HAL_OK) {
            return false;
        }

        // enable promiscuous mode
        ETH_MACFilterConfigTypeDef filter_conf;
        HAL_ETH_GetMACFilterConfig(&heth, &filter_conf);
        filter_conf.PromiscuousMode = ENABLE;
        filter_conf.PassAllMulticast = ENABLE;
        return HAL_ETH_SetMACFilterConfig(&heth, &filter_conf) == HAL_OK;
    }

    bool EthDriver::readPhy(uint32_t reg, uint32_t& value) {
        return HAL_ETH_ReadPHYRegister(&heth, phy_address, reg, &value) == HAL_OK;
    }

    bool EthDriver::findPhy() {
        for (uint32_t address = 0; address < MDIO_ADDRESS_COUNT; ++address) {
            uint32_t id = 0;
            if (HAL_ETH_ReadPHYRegister(&heth, address, PHY_ID1, &id) == HAL_OK && id == TI_ID1) {
                phy_address = address;
                return true;
            }
        }
        return false;
    }

    PortState EthDriver::bringLinkUp() {
        uint32_t status = 0;
        if (!readPhy(PHY_STS, status)) {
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

    void EthDriver::syncLinkWithPhy() {
        uint32_t status = 0;
        // the link bit latches low, so the first read clears an old drop
        if (!readPhy(PHY_BMSR, status) || !readPhy(PHY_BMSR, status)) {
            return;
        }
        const bool phy_up = (status & BMSR_LINK) != 0 && (status & BMSR_AUTONEG_DONE) != 0;
        if (phy_up == isLinkUp()) {
            return;
        }
        if (phy_up) {
            port_state = bringLinkUp();
        }
        else {
            HAL_ETH_Stop_IT(&heth);
            port_state = PortState::down;
        }
        eth_bridge::shared.port_state.store(port_state);
    }

    // true when it stopped at the turn limit, so frames may still be waiting
    bool EthDriver::readFrames() {
        void* frame_ptr = nullptr;
        for (uint32_t read = 0; read < RX_FRAMES_PER_TURN; ++read) {
            if (HAL_ETH_ReadData(&heth, &frame_ptr) != HAL_OK) {
                return false;
            }
            const void* const received = frame_ptr;
            frame_ptr = nullptr;
            if (received != nullptr && received_whole) {
                handleEthRx(static_cast<const uint8_t*>(received), received_length);
            }
        }
        return true;
    }

    // initialize EthDriver
    void EthDriver::init() {
        if (rx_semaphore != nullptr) {
            return;
        }

        mac_address = eth_bridge::shared.mac_address;
        resetPhy();
        if (!initMac()) {
            eth_bridge::shared.port_state.store(PortState::no_rmii_clock);
            return;
        }
        if (!findPhy()) {
            eth_bridge::shared.port_state.store(PortState::no_phy);
            return;
        }

        __HAL_RCC_DMA2_CLK_ENABLE();

        // create rtos rx semaphore before starting interrupts
        rx_semaphore = osSemaphoreNew(1, 0, nullptr);
        if (rx_semaphore == nullptr) {
            Error_Handler();
        }

        // start ethernet interrupts
        eth_bridge::listen(eth_bridge::HSEM_RX_RING, HSEM2_IRQn);
        HAL_NVIC_SetPriority(ETH_IRQn, configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, 0);
        HAL_NVIC_EnableIRQ(ETH_IRQn);
        eth_bridge::shared.phy_address.store(phy_address);
        eth_bridge::shared.port_state.store(port_state);

        // last, since at this priority the task runs before init returns
        const osThreadAttr_t rx_attr = {
            .name = "EthRxTask",
            .attr_bits = 0,
            .cb_mem = nullptr,
            .cb_size = 0,
            .stack_mem = nullptr,
            .stack_size = 1024 * 4,
            .priority = (osPriority_t)osPriorityRealtime,
            .tz_module = 0,
            .reserved = 0
        };
        rx_task = osThreadNew(rxTaskEntry, nullptr, &rx_attr);
        if (rx_task == nullptr) {
            Error_Handler();
        }
    }

    // entry function for rx monitor task
    void EthDriver::rxTaskEntry(void* argument) {
        static_cast<void>(argument);
        EthDriver& driver = EthDriver::getInstance();
        uint32_t last_poll_ms = osKernelGetTickCount() - LINK_POLL_MS;
        uint64_t window_start_us = nowUs();
        uint64_t idle_us = 0;

        for (;;) {
            const uint64_t wait_start_us = nowUs();
            static_cast<void>(osSemaphoreAcquire(driver.rx_semaphore, DEADLINE_POLL_MS));
            const uint64_t woke_us = nowUs();
            idle_us += woke_us - wait_start_us;
            if (const uint64_t window_us = woke_us - window_start_us; window_us >= LOAD_WINDOW_MS * 1000U) {
                const uint64_t busy_us = window_us > idle_us ? window_us - idle_us : 0;
                eth_bridge::shared.cm4_load_pct.store(static_cast<uint32_t>(busy_us * 100 / window_us));
                window_start_us = woke_us;
                idle_us = 0;
            }
            bool more = driver.isLinkUp();
            while (more) {
                more = driver.readFrames();
                checkRxBuf();
            }
            checkRxBuf();
            if (osKernelGetTickCount() - last_poll_ms >= LINK_POLL_MS) {
                last_poll_ms = osKernelGetTickCount();
                driver.syncLinkWithPhy();
            }
        }
    }

    // transmit an ethernet frame
    bool EthDriver::sendFrame(const uint8_t* frame, uint16_t len) {
        // check for invalid frame
        if (frame == nullptr || len == 0 || len > MTU || !isLinkUp()) {
            return false;
        }

        // the DMA reads the frame where it sits in the ring, since a CM4 copy out of AXI SRAM is as slow as one in
        ETH_BufferTypeDef eth_buffer{};
        eth_buffer.buffer = const_cast<uint8_t*>(frame);
        eth_buffer.len = len;

        // create tx_config
        ETH_TxPacketConfigTypeDef tx_config{};
        tx_config.Attributes = ETH_TX_PACKETS_FEATURES_CRCPAD;
        tx_config.CRCPadCtrl = ETH_CRC_PAD_INSERT;
        tx_config.Length = len;
        tx_config.TxBuffer = &eth_buffer;

        // blocks until the DMA has read the frame, so its slot can be popped
        return HAL_ETH_Transmit(&heth, &tx_config, TX_TIMEOUT_MS) == HAL_OK;
    }
}

// hal ethernet callbacks
extern "C" {
    void ETH_IRQHandler(void) { HAL_ETH_IRQHandler(&heth); }

    void HSEM2_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

    void HAL_HSEM_FreeCallback(uint32_t mask) {
        if (mrover::eth_bridge::take_notification(mrover::eth_bridge::HSEM_RX_RING, mask)) {
            mrover::EthDriver::getInstance().notifyRxFromISR();
        }
    }

    void HAL_ETH_RxCpltCallback(ETH_HandleTypeDef* handlerEth) {
        static_cast<void>(handlerEth);
        mrover::EthDriver::getInstance().notifyRxFromISR();
    }

    // with every descriptor full the DMA stops raising receive interrupts until it is drained
    void HAL_ETH_ErrorCallback(ETH_HandleTypeDef* handlerEth) {
        if ((HAL_ETH_GetDMAError(handlerEth) & ETH_DMACSR_RBU) == ETH_DMACSR_RBU) {
            mrover::EthDriver::getInstance().notifyRxFromISR();
        }
    }

    void HAL_ETH_RxAllocateCallback(uint8_t** buff) {
        *buff = rx_pool[rx_pool_alloc_idx].bytes.data();
        rx_pool_alloc_idx = (rx_pool_alloc_idx + 1) % ETH_RX_BUFFER_CNT;
    }

    // a buffer holds a whole frame, so a frame spanning two is malformed and dropped
    void HAL_ETH_RxLinkCallback(void** pStart, void** pEnd, uint8_t* buff, uint16_t Length) {
        if (*pStart == nullptr) {
            *pStart = buff;
            received_length = Length;
            received_whole = true;
        }
        else {
            received_whole = false;
        }
        *pEnd = buff;
    }
}
