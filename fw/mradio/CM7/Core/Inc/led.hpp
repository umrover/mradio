#pragma once

#include "links.hpp"

// on once initialized, blinks on heartbeat
namespace mrover::led {

[[nodiscard]] bool init();
void set_initialized(Link link, bool initialized);
void mark_system_ready();

} // namespace mrover::led
