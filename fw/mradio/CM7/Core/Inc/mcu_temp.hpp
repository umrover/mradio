#pragma once

#include <cstdint>
#include <optional>

// the H745 die sensor on ADC3, read on demand from one task at a time
namespace mrover::mcu_temp {

[[nodiscard]] bool start();
std::optional<int32_t> read_c();

} // namespace mrover::mcu_temp
