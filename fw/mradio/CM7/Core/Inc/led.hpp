#pragma once

#include "links.hpp"

// led's on once relevant module initialized, blinks on ping message
namespace mrover::led {

[[nodiscard]] bool init();

// Called when initing or de-initing a link to turn relevant leds on and off
void set_initialized(Link link, bool initialized);

// Called when everything is initialized (modules, ethernet, mcu, etc)
void mark_system_ready();

} // namespace mrover::led
