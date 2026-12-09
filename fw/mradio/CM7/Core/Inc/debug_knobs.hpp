#pragma once

// Bench overrides written over SWD while the firmware runs, see the layout in debug_knobs.cpp
extern "C" bool mradio_tx_traveling_pilots_allowed(void);
