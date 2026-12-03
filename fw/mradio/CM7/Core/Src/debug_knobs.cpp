#include "debug_knobs.hpp"

#include <array>
#include <cstdint>

namespace mrover::debug_knobs {
namespace {

// "KNOB", since the section is never zeroed and holds garbage after a power cycle
constexpr std::uint32_t VALID_MAGIC = 0x4B4E4F42;

// in the last 8 bytes of SRAM4, 0x3800FFF8, uncached by MPU region 1, with each field -1 for unset
struct Knobs {
    std::uint32_t magic;
    // held the removed HaLow rate override, kept so the pilots byte stays at 0x3800FFFF
    std::array<std::int8_t, 3> reserved;
    // 0 sends without traveling pilots even when the peer supports them
    std::int8_t tx_traveling_pilots;
};

[[gnu::section(".debug_knobs")]] volatile Knobs knobs;

bool valid() { return knobs.magic == VALID_MAGIC; }

} // namespace
} // namespace mrover::debug_knobs

extern "C" bool mradio_tx_traveling_pilots_allowed(void) {
    using namespace mrover::debug_knobs;
    return !valid() || knobs.tx_traveling_pilots != 0;
}
