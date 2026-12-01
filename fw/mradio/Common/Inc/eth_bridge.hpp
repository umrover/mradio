#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "stm32h7xx_hal.h"

// CM4 owns the Ethernet MAC and CM7 owns lwIP, and frames cross between them through SRAM4
namespace mrover::eth_bridge {

constexpr std::size_t FRAME_BYTES = 1536;
constexpr std::uint32_t RING_SLOTS = 16;
static_assert((RING_SLOTS & (RING_SLOTS - 1)) == 0, "the indices wrap at 2^32, which must stay a slot boundary");

// HSEM 0 is the boot handshake in both main.c files
constexpr std::uint32_t HSEM_FRAMES_FOR_CM7 = 1;
constexpr std::uint32_t HSEM_FRAMES_FOR_CM4 = 2;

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

struct Frame {
    std::uint16_t length = 0;
    std::array<std::uint8_t, FRAME_BYTES> bytes{};
};

// one core only produces and the other only consumes, so ordered loads and stores are enough
class FrameRing {
public:
    void reset();
    Frame *reserve();
    void commit();
    const Frame *front() const;
    void pop();

private:
    std::atomic<std::uint32_t> m_head{0};
    std::atomic<std::uint32_t> m_tail{0};
    std::array<Frame, RING_SLOTS> m_slots{};
};

using MacAddress = std::array<std::uint8_t, 6>;

struct Shared {
    // CM4 bus faults on the unique ID, so CM7 derives the address and hands it over
    MacAddress mac_address{};
    std::atomic<PortState> port_state{PortState::starting};
    std::atomic<std::uint32_t> phy_address{0};
    std::atomic<std::uint32_t> dropped_for_cm7{0};
    std::atomic<std::uint32_t> dropped_for_cm4{0};
    FrameRing for_cm7;
    FrameRing for_cm4;
};

static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(sizeof(Shared) <= 64 * 1024, "SRAM4 is 64 KB");

extern Shared shared;

// CM7 runs this before it releases CM4, since SRAM4 keeps its contents across resets
void reset();
void notify(std::uint32_t semaphore);
void listen(std::uint32_t semaphore, IRQn_Type irq);
// true when the HSEM interrupt was for this semaphore, which rearms it
bool take_notification(std::uint32_t semaphore, std::uint32_t mask);

} // namespace mrover::eth_bridge

extern "C" void eth_bridge_reset(void);
