#pragma once

#include <cstdint>
#include <optional>

namespace mrover::mcu_stats {

[[nodiscard]] bool init();

// the H745 die sensor on ADC3 for temp
std::optional<int32_t> temp_c();

struct CpuSample {
    std::uint64_t idle_us = 0;
    std::uint64_t at_us = 0;
};

// % of time since last sample that the CPU was not idle
// then moves last sample to now
std::uint32_t get_cpu_util_pct_since(CpuSample &last);

} // namespace mrover::mcu_stats
