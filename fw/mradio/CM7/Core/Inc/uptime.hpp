#pragma once

#include <cstdint>

namespace mrover::uptime {

// HAL_GetTick wraps after 49.7 days, this does not
std::uint64_t ms();

struct LoadMark {
    std::uint64_t idle_us = 0;
    std::uint64_t at_us = 0;
};

// percent of the time since mark that the CPU was not idle, then moves mark to now
std::uint32_t load_pct_since(LoadMark &mark);

} // namespace mrover::uptime
