#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "stm32h7xx_hal.h"

// CM4 owns the Ethernet MAC and CM7 owns lwIP, and this block sits beside the two ring buffers in AXI SRAM
namespace mrover::eth_bridge {

// HSEM 0 is the boot handshake in both main.c files
constexpr std::uint32_t HSEM_TX_RING = 1;
constexpr std::uint32_t HSEM_RX_RING = 2;

enum class PortState : std::uint32_t {
    starting,
    no_rmii_clock,
    no_phy,
    down,
    up_10_half,
    up_10_full,
    up_100_half,
    up_100_full,
};

using MacAddress = std::array<std::uint8_t, 6>;

struct Shared {
    // CM4 bus faults on the unique ID, so CM7 derives the address and hands it over
    MacAddress mac_address{};
    std::atomic<PortState> port_state{PortState::starting};
    std::atomic<std::uint32_t> phy_address{0};
    std::atomic<std::uint32_t> tx_ring_dropped{0};
    std::atomic<std::uint32_t> rx_ring_dropped{0};
    // CM4's Ethernet task's busy share of the last second, which leaves out its interrupts
    std::atomic<std::uint32_t> cm4_load_pct{0};
};

extern Shared shared;

// CM7 caches this block write-through, so it drops its copy of anything CM4 writes before reading it
void refresh(const void *address, std::size_t bytes);

template <typename T> T read_from_cm4(const std::atomic<T> &field) {
    refresh(&field, sizeof field);
    return field.load(std::memory_order_acquire);
}

// copies into a ring slot, which CM4 does with DMA2 in 1.6k cycles where its own copy into AXI SRAM took 27k
void copy_to_ring(std::uint8_t *slot, const std::uint8_t *source, std::uint16_t length);

// each counter has one writing core, and CM7 bus faulted on ldrex when the block was in SRAM4
inline void count_drop(std::atomic<std::uint32_t> &counter) {
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// CM7 runs this before it releases CM4, since SRAM keeps its contents across resets
void reset();
void notify(std::uint32_t semaphore);
void listen(std::uint32_t semaphore, IRQn_Type irq);
// true when the HSEM interrupt was for this semaphore, which rearms it
bool take_notification(std::uint32_t semaphore, std::uint32_t mask);

} // namespace mrover::eth_bridge

extern "C" void eth_bridge_reset(void);
