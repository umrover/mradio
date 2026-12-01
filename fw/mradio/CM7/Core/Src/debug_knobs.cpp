#include "debug_knobs.hpp"

#include <cstdio>

#include "mmwlan.h"

namespace mrover::debug_knobs {
namespace {

// "KNOB", since the section is never zeroed and holds garbage after a power cycle
constexpr std::uint32_t VALID_MAGIC = 0x4B4E4F42;
constexpr std::int8_t UNSET = -1;

// in the last 8 bytes of SRAM4, 0x3800FFF8, uncached by MPU region 1, with each field -1 for unset
struct Knobs {
    std::uint32_t magic;
    std::int8_t halow_mcs;
    std::int8_t halow_bw_mhz;
    // 0 short, 1 long, as enum mmwlan_gi
    std::int8_t halow_gi;
    // 0 sends without traveling pilots even when the peer supports them
    std::int8_t tx_traveling_pilots;
};

[[gnu::section(".debug_knobs")]] volatile Knobs knobs;

bool valid() { return knobs.magic == VALID_MAGIC; }

struct RateOverride {
    std::int8_t mcs = UNSET;
    std::int8_t bw_mhz = UNSET;
    std::int8_t gi = UNSET;
    bool operator==(const RateOverride &) const = default;
};

RateOverride applied;

} // namespace

void apply_halow_rate_override() {
    const RateOverride wanted = valid() ? RateOverride{knobs.halow_mcs, knobs.halow_bw_mhz, knobs.halow_gi}
                                        : RateOverride{};
    if (wanted == applied) {
        return;
    }
    const mmwlan_status status = mmwlan_ate_override_rate_control(
        static_cast<mmwlan_mcs>(wanted.mcs), static_cast<mmwlan_bw>(wanted.bw_mhz),
        static_cast<mmwlan_gi>(wanted.gi));
    if (status != MMWLAN_SUCCESS) {
        std::printf("knobs: halow rate override failed (%d)\n", static_cast<int>(status));
        return;
    }
    applied = wanted;
    std::printf("knobs: halow rate override mcs %d bw %d gi %d\n", wanted.mcs, wanted.bw_mhz, wanted.gi);
}

} // namespace mrover::debug_knobs

extern "C" bool mradio_tx_traveling_pilots_allowed(void) {
    using namespace mrover::debug_knobs;
    return !valid() || knobs.tx_traveling_pilots != 0;
}
