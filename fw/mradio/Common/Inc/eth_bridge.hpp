#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "stm32h7xx_hal.h"

// CM4 owns the Ethernet MAC and CM7 owns lwIP, and this block in SRAM4 sits beside the two ring buffers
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
};

extern Shared shared;

// CM7 runs this before it releases CM4, since SRAM4 keeps its contents across resets
void reset();
void notify(std::uint32_t semaphore);
void listen(std::uint32_t semaphore, IRQn_Type irq);
// true when the HSEM interrupt was for this semaphore, which rearms it
bool take_notification(std::uint32_t semaphore, std::uint32_t mask);

} // namespace mrover::eth_bridge

extern "C" void eth_bridge_reset(void);
