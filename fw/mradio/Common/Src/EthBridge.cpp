#include "EthBridge.hpp"

#include <algorithm>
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
        shared.port_rules.seq.store(0);
        shared.port_rules.count = 0;
        for (std::size_t i = 0; i < NUM_PACKET_PRIORITIES; ++i) {
            const auto priority = static_cast<PacketPriority>(i);
            tx_ring_bufs[i].init(HSEM_TX_RING, priority);
            rx_ring_bufs[i].init(HSEM_RX_RING, priority);
        }
    }

    // sets port priority rules, maximum of MAX_PORT_RULES allowed
    void set_port_rules(const PortRule *rules, std::size_t count) {
        const std::size_t clamped = std::min(count, MAX_PORT_RULES);
        const std::uint32_t seq = shared.port_rules.seq.load(std::memory_order_relaxed);

        shared.port_rules.seq.store(seq + 1, std::memory_order_release);
        shared.port_rules.count = static_cast<std::uint32_t>(clamped);
        for (std::size_t i = 0; i < clamped; ++i) {
            shared.port_rules.rules[i] = rules[i];
        }
        shared.port_rules.seq.store(seq + 2, std::memory_order_release);
    }

    // copies shared port rules into local port rules cached copy
    void PortRuleCache::sync() {
        while (true) {
            const std::uint32_t seq1 = read_from_cm4(shared.port_rules.seq);
            if ((seq1 & 1U) != 0) {
                continue;
            }
            if (seq1 == m_seq) {
                return;
            }

            refresh(&shared.port_rules.count, sizeof(shared.port_rules.count) + sizeof(shared.port_rules.rules));
            const std::uint32_t count = std::min<std::uint32_t>(shared.port_rules.count, MAX_PORT_RULES);
            std::array<PortRule, MAX_PORT_RULES> next_rules{};
            for (std::size_t i = 0; i < count; ++i) {
                next_rules[i] = shared.port_rules.rules[i];
            }
            
            std::atomic_thread_fence(std::memory_order_acquire);
            const std::uint32_t seq2 = read_from_cm4(shared.port_rules.seq);
            if (seq1 == seq2) {
                m_count = count;
                m_rules = next_rules;
                m_seq = seq2;
                return;
            }
        }
    }

    // classifies a packet's priority and if it is a udp packet
    ClassifiedFrame PortRuleCache::classify(const std::uint8_t *frame, std::uint16_t len) {
        if (frame == nullptr || len < 14) {
            return {.priority = PacketPriority::HIGH, .link = TunnelLink::halow, .is_udp = false};
        }

        const std::uint16_t ether_type = static_cast<std::uint16_t>((static_cast<std::uint16_t>(frame[12]) << 8) | frame[13]);
        if (ether_type != 0x0800 || len < 34) {
            return {.priority = PacketPriority::HIGH, .link = TunnelLink::halow, .is_udp = false};
        }

        const std::uint8_t ver_ihl = frame[14];
        const std::uint16_t ihl_bytes = static_cast<std::uint16_t>(ver_ihl & 0x0FU) * 4U;
        const std::uint16_t frag_field = static_cast<std::uint16_t>((static_cast<std::uint16_t>(frame[20]) << 8) | frame[21]);
        const std::uint8_t ip_proto = frame[23];

        if ((ver_ihl >> 4) != 4 || ihl_bytes < 20 || ip_proto != 17 || (frag_field & 0x1FFFU) != 0 || len < 14U + ihl_bytes + 8U) {
            return {.priority = PacketPriority::HIGH, .link = TunnelLink::halow, .is_udp = false};
        }

        if (read_from_cm4(shared.port_rules.seq) != m_seq) {
            sync();
        }

        const std::uint16_t dst_port = static_cast<std::uint16_t>((static_cast<std::uint16_t>(frame[14U + ihl_bytes + 2U]) << 8) | frame[14U + ihl_bytes + 3U]);
        PacketPriority best = PacketPriority::LOW;
        TunnelLink link = TunnelLink::halow;
        for (std::size_t i = 0; i < m_count; ++i) {
            const PortRule &rule = m_rules[i];
            if (dst_port >= rule.port_begin && dst_port <= rule.port_end) {
                best = std::max(best, rule.priority);
                // use min because halow < wifi
                link = std::min(link, rule.link);
            }
        }

        return {.priority = best, .link = link, .is_udp = true};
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
