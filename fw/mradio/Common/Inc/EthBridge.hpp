#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "PacketInfo.hpp"
#include "PortRule.hpp"
#include "tunnel_links.hpp"
#include "stm32h7xx_hal.h"

namespace mrover {
    // semaphores for signaling when packets enter ring buffers
    constexpr std::uint32_t HSEM_TX_RING = 1;
    constexpr std::uint32_t HSEM_RX_RING = 2;

    // ethernet port state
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

    // ethernet mac address
    using MacAddress = std::array<std::uint8_t, 6>;

    // struct for shared data other than ring buffers
    struct Shared {
        MacAddress mac_address{};
        std::atomic<PortState> port_state{PortState::starting};
        std::atomic<std::uint32_t> phy_address{0};
        std::array<std::atomic<std::uint32_t>, NUM_PACKET_PRIORITIES> tx_ring_dropped{};
        std::array<std::atomic<std::uint32_t>, NUM_PACKET_PRIORITIES> rx_ring_dropped{};
        std::atomic<std::uint32_t> cm4_load_pct{0};
        PortRuleTable port_rules{};
    };

    extern Shared shared;

    // publishes updated port priority rules from CM7 into shared memory
    void set_port_rules(const PortRule *rules, std::size_t count);

    // invalidates CM7 cache data when CM4 writes to shared memory
    void refresh(const void *address, std::size_t bytes);

    // helper for reading data from shared memory
    template <typename T> T read_from_cm4(const std::atomic<T> &field) {
        refresh(&field, sizeof field);
        return field.load(std::memory_order_acquire);
    }

    // copies into a ring slot
    void copy_to_ring(std::uint8_t *slot, const std::uint8_t *source, std::uint16_t length);

    // counts drops
    inline void count_drop(std::atomic<std::uint32_t> &counter) {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    // CM7 runs this before it releases CM4
    void reset();

    // notifies a waiting task
    void notify(std::uint32_t semaphore);

    // task listens on a given semaphore for a notify call
    void listen(std::uint32_t semaphore, IRQn_Type irq);

    // true when the HSEM interrupt was for this semaphore, which rearms it
    bool take_notification(std::uint32_t semaphore, std::uint32_t mask);
}

// reset ethernet bridge
extern "C" void eth_bridge_reset(void);
