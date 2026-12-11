#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "config.hpp"

namespace mrover::control {

// called with the tcpip core lock held
using PatchDone = void (*)(std::uint32_t tag, std::optional<config::ApiError> error);

// call once the tcpip thread runs
[[nodiscard]] bool init();

// false when the queue is full
[[nodiscard]] bool submit_patch(std::string body, std::uint32_t tag, PatchDone done);

} // namespace mrover::control
