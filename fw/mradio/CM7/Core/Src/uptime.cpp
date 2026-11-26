#include "uptime.hpp"

#include "stm32h7xx_hal.h"

namespace {

volatile std::uint64_t uptime_ms = 0;

} // namespace

namespace mrover::uptime {

std::uint64_t ms() {
    // the tick interrupt can land between the two halves of a 64-bit read, so read until two agree
    std::uint64_t first = 0;
    std::uint64_t second = 0;
    do {
        first = uptime_ms;
        second = uptime_ms;
    } while (first != second);
    return first;
}

} // namespace mrover::uptime

// replaces the weak HAL definition, which only advances the 32-bit uwTick
extern "C" void HAL_IncTick(void) {
    uwTick += static_cast<std::uint32_t>(uwTickFreq);
    uptime_ms = uptime_ms + static_cast<std::uint32_t>(uwTickFreq);
}
