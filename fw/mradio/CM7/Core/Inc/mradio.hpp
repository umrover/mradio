#pragma once

#include <string_view>

#include "config.hpp"
#include "links.hpp"

namespace mrover {

std::string_view peer_ip(Link link);

void apply_config(const config::Config &before, const config::Config &after);

// the current config with the tuning the radios actually run
// distinct from the config the radio started with
config::Config running_config();

} // namespace mrover
