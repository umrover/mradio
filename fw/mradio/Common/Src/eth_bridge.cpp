#include "eth_bridge.hpp"

#include "FreeRTOS.h"
#include "RingBuffer.hpp"

namespace mrover::eth_bridge {

// constant initialized, so neither core's startup code writes it, see eth_bridge.ld
[[gnu::section(".eth_bridge")]] constinit Shared shared;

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
    shared.tx_ring_dropped.store(0);
    shared.rx_ring_dropped.store(0);
    shared.cm4_load_pct.store(0);
    tx_ring_buf.init();
    rx_ring_buf.init();
}

void refresh(const void *address, std::size_t bytes) {
#if defined(CORE_CM7)
    SCB_InvalidateDCache_by_Addr(const_cast<void *>(address), static_cast<std::int32_t>(bytes));
#else
    static_cast<void>(address);
    static_cast<void>(bytes);
#endif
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

extern "C" void eth_bridge_wait_for_cm4(uint32_t timeout_ms) {
    using mrover::eth_bridge::PortState;
    const uint32_t start_ms = HAL_GetTick();
    while (mrover::eth_bridge::read_from_cm4(mrover::eth_bridge::shared.port_state) ==
               PortState::starting &&
           HAL_GetTick() - start_ms < timeout_ms) {
    }
}
