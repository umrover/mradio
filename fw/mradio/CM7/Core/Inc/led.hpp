#pragma once

#include "links.hpp"

// on once initialized, blinks on heartbeat
namespace mrover::led {

[[nodiscard]] bool init();
void mark_initialized(Link link);
void mark_system_ready();

} // namespace mrover::led
