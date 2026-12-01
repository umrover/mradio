#include "eth_bridge.hpp"

#include "FreeRTOS.h"

namespace mrover::eth_bridge {

// constant initialized, so neither core's startup code writes it, see sram4.ld
[[gnu::section(".eth_bridge")]] constinit Shared shared;

void FrameRing::reset() {
    m_head.store(0);
    m_tail.store(0);
}

Frame *FrameRing::reserve() {
    const std::uint32_t head = m_head.load(std::memory_order_relaxed);
    if (head - m_tail.load(std::memory_order_acquire) == RING_SLOTS) {
        return nullptr;
    }
    return &m_slots[head % RING_SLOTS];
}

void FrameRing::commit() {
    m_head.store(m_head.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

const Frame *FrameRing::front() const {
    const std::uint32_t tail = m_tail.load(std::memory_order_relaxed);
    if (m_head.load(std::memory_order_acquire) == tail) {
        return nullptr;
    }
    return &m_slots[tail % RING_SLOTS];
}

void FrameRing::pop() {
    m_tail.store(m_tail.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

namespace {

// locally administered, from the chip's unique ID so boards on one switch differ
MacAddress board_mac_address() {
    const std::uint32_t uid = HAL_GetUIDw0() ^ HAL_GetUIDw1() ^ HAL_GetUIDw2();
    return {0x02,
            0x80,
            0xE1,
            static_cast<std::uint8_t>(uid >> 16),
            static_cast<std::uint8_t>(uid >> 8),
            static_cast<std::uint8_t>(uid)};
}

} // namespace

void reset() {
    shared.mac_address = board_mac_address();
    shared.port_state.store(PortState::starting);
    shared.phy_address.store(0);
    shared.dropped_for_cm7.store(0);
    shared.dropped_for_cm4.store(0);
    shared.for_cm7.reset();
    shared.for_cm4.reset();
}

void notify(std::uint32_t semaphore) {
    // the release raises the HSEM interrupt on whichever core listens for this semaphore
    if (HAL_HSEM_FastTake(semaphore) == HAL_OK) {
        HAL_HSEM_Release(semaphore, 0);
    }
}

void listen(std::uint32_t semaphore, IRQn_Type irq) {
    __HAL_RCC_HSEM_CLK_ENABLE();
    HAL_HSEM_ActivateNotification(__HAL_HSEM_SEMID_TO_MASK(semaphore));
    HAL_NVIC_SetPriority(irq, configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, 0);
    HAL_NVIC_EnableIRQ(irq);
}

bool take_notification(std::uint32_t semaphore, std::uint32_t mask) {
    const std::uint32_t own_mask = __HAL_HSEM_SEMID_TO_MASK(semaphore);
    if ((mask & own_mask) == 0) {
        return false;
    }
    // the HAL masks a semaphore's interrupt once it fires
    HAL_HSEM_ActivateNotification(own_mask);
    return true;
}

} // namespace mrover::eth_bridge

extern "C" void eth_bridge_reset(void) { mrover::eth_bridge::reset(); }
