#pragma once

#include <cstdint>

namespace mrover::uptime {

// HAL_GetTick wraps after 49.7 days, this does not
std::uint64_t ms();

} // namespace mrover::uptime
