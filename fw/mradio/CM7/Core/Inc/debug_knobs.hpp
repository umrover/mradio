#pragma once

#include <cstdint>

// Bench overrides written over SWD while the firmware runs, see the layout in debug_knobs.cpp
namespace mrover::debug_knobs {

// applies a changed HaLow rate override, called once a window by the link test
void apply_halow_rate_override();

} // namespace mrover::debug_knobs

extern "C" bool mradio_tx_traveling_pilots_allowed(void);
