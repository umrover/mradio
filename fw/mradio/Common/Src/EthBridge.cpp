#include "EthBridge.hpp"

#include <cstring>

#include "FreeRTOS.h"
#include "RingBuffer.hpp"

namespace mrover {
    // shared data between cores
    [[gnu::section(".eth_bridge")]] constinit Shared shared;

    // gets the board's mac address
    MacAddress board_mac_address() {
        const std::uint32_t uid = HAL_GetUIDw0() ^ HAL_GetUIDw1() ^ HAL_GetUIDw2();
        return {0x02,
                0x80,
                0xE1,
                static_cast<std::uint8_t>(uid >> 16),
                static_cast<std::uint8_t>(uid >> 8),
                static_cast<std::uint8_t>(uid)};
    }

    // re-initialize relevant data for EthBridge
    void reset() {
        shared.mac_address = board_mac_address();
        shared.port_state.store(PortState::starting);
        shared.phy_address.store(0);
        for (auto &counter : shared.tx_ring_dropped) {
            counter.store(0);
        }
        for (auto &counter : shared.rx_ring_dropped) {
            counter.store(0);
        }
        shared.cm4_load_pct.store(0);
        shared.port_rules.active.store(0);
        shared.port_rules.sets = {};
        for (std::size_t i = 0; i < NUM_PACKET_PRIORITIES; ++i) {
            const auto priority = static_cast<PacketPriority>(i);
            tx_ring_bufs[i].init(HSEM_TX_RING, priority);
            rx_ring_bufs[i].init(HSEM_RX_RING, priority);
        }
    }

    // copies a packet to ring buffer using dma
    void copy_to_ring(std::uint8_t *slot, const std::uint8_t *source, std::uint16_t length) {
    #if defined(CORE_CM4)
        constexpr std::uint32_t dma_burst_bytes = 16;
        constexpr std::uint32_t dma_polls_max = 100000;
        DMA_Stream_TypeDef *const stream = DMA2_Stream0;
        const std::uint32_t bursts = (length + dma_burst_bytes - 1) / dma_burst_bytes;

        stream->CR &= ~DMA_SxCR_EN;
        while ((stream->CR & DMA_SxCR_EN) != 0) {}

        DMA2->LIFCR = DMA_LIFCR_CTCIF0 | DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTEIF0 | DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CFEIF0;
        stream->PAR = reinterpret_cast<std::uint32_t>(source);
        stream->M0AR = reinterpret_cast<std::uint32_t>(slot);
        stream->NDTR = bursts * dma_burst_bytes / sizeof(std::uint32_t);
        stream->FCR = DMA_SxFCR_DMDIS | DMA_SxFCR_FTH;
        stream->CR = DMA_SxCR_DIR_1 | DMA_SxCR_PINC | DMA_SxCR_MINC | DMA_SxCR_PSIZE_1 | DMA_SxCR_MSIZE_1 | DMA_SxCR_PBURST_0 | DMA_SxCR_MBURST_0 | DMA_SxCR_PL_1 | DMA_SxCR_EN;
        
        for (std::uint32_t poll = 0; poll < dma_polls_max; ++poll) {
            const std::uint32_t status = DMA2->LISR;
            if ((status & DMA_LISR_TCIF0) != 0) {
                return;
            }
            if ((status & (DMA_LISR_TEIF0 | DMA_LISR_DMEIF0)) != 0) {
                break;
            }
        }

        stream->CR &= ~DMA_SxCR_EN;
    #endif
        std::memcpy(slot, source, length);
    }

    // invalidates cache so CM7 core is aligned with CM4 core
    void refresh(const void *address, std::size_t bytes) {
    #if defined(CORE_CM7)
        SCB_InvalidateDCache_by_Addr(const_cast<void *>(address), static_cast<std::int32_t>(bytes));
    #else
        static_cast<void>(address);
        static_cast<void>(bytes);
    #endif
    }

    // notifies waiting task
    void notify(std::uint32_t semaphore) {
        if (HAL_HSEM_FastTake(semaphore) == HAL_OK) {
            HAL_HSEM_Release(semaphore, 0);
        }
    }

    // task listens on a given semaphore for a notify call
    void listen(std::uint32_t semaphore, IRQn_Type irq) {
        __HAL_RCC_HSEM_CLK_ENABLE();
        HAL_HSEM_ActivateNotification(__HAL_HSEM_SEMID_TO_MASK(semaphore));
        HAL_NVIC_SetPriority(irq, configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, 0);
        HAL_NVIC_EnableIRQ(irq);
    }

    // true when the HSEM interrupt was for this semaphore, which rearms it
    bool take_notification(std::uint32_t semaphore, std::uint32_t mask) {
        const std::uint32_t own_mask = __HAL_HSEM_SEMID_TO_MASK(semaphore);
        if ((mask & own_mask) == 0) {
            return false;
        }

        HAL_HSEM_ActivateNotification(own_mask);
        return true;
    }
}

extern "C" {
    // reset ethernet bridge
    void eth_bridge_reset(void) {
        mrover::reset();
    }

    // syncs ethernet bridge with CM4 core
    void eth_bridge_wait_for_cm4(uint32_t timeout_ms) {
        using mrover::PortState;
        const uint32_t start_ms = HAL_GetTick();
        while (mrover::read_from_cm4(mrover::shared.port_state) == PortState::starting && HAL_GetTick() - start_ms < timeout_ms) {}
    }
}
