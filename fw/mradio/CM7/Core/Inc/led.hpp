#pragma once

namespace mrover::led {

[[nodiscard]] bool init();

// called when system fully initialized
void mark_system_ready();

} // namespace mrover::led
