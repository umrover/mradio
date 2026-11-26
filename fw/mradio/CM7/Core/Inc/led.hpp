#pragma once

#include "config.hpp"

// off is failed or not started, on is started, and each answered heartbeat blinks a link LED off
namespace mrover::led {

[[nodiscard]] bool start();
void mark_started(config::Link link);
void mark_system_ready();

} // namespace mrover::led
