#include "uptime.hpp"

#include "FreeRTOS.h"
#include "stm32h7xx_hal.h"

namespace {

volatile std::uint64_t uptime_ms = 0;

} // namespace

namespace mrover::uptime {

std::uint64_t ms() {
    // the tick interrupt can land between the two halves of a 64-bit read
    // read until two agree
    std::uint64_t first = 0;
    std::uint64_t second = 0;
    do {
        first = uptime_ms;
        second = uptime_ms;
    } while (first != second);
    return first;
}

} // namespace mrover::uptime

extern "C" std::uint64_t mradio_uptime_us(void) {
    std::uint64_t whole_ms = 0;
    std::uint32_t within_tick_us = 0;
    do {
        whole_ms = mrover::uptime::ms();
        within_tick_us = TIM6->CNT;
        // the counter wrapped but the tick is not counted yet, as when FreeRTOS masks it
        if ((TIM6->SR & TIM_SR_UIF) != 0U) {
            within_tick_us = TIM6->CNT + TIM6->ARR + 1U;
        }
    } while (whole_ms != mrover::uptime::ms());
    return whole_ms * 1000U + within_tick_us;
}

// replaces the weak HAL definition
extern "C" void HAL_IncTick(void) {
    uwTick += static_cast<std::uint32_t>(uwTickFreq);
    uptime_ms = uptime_ms + static_cast<std::uint32_t>(uwTickFreq);
}
