#pragma once

#include <string_view>

#include "config.hpp"
#include "links.hpp"

namespace mrover {

// the peer's address on a link this board runs, empty for the others
std::string_view peer_ip(Link link);
void apply_config(const config::Config &before, const config::Config &after);
// the current config with the tuning the radios actually run
config::Config running_config();

} // namespace mrover
