#pragma once

#include <string_view>

#include "lwip/ip4_addr.h"
#include "links.hpp"
#include "lwip/netif.h"

namespace mrover::eth {

// needs the tcpip thread running, false when the MAC gets no RMII clock or finds no PHY
[[nodiscard]] bool init(const ip4_addr_t &ip, const ip4_addr_t &mask);

netif &interface();

void set_tunnel_link(TunnelLink link);

// "down", or speed and duplex such as "100F"
std::string_view link_state();

} // namespace mrover::eth
