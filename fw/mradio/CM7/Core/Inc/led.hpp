#pragma once

#include "config.hpp"

// on once initialized, blinks on heartbeat
namespace mrover::led {

[[nodiscard]] bool init();
void mark_initialized(config::Link link);
void mark_system_ready();

} // namespace mrover::led
