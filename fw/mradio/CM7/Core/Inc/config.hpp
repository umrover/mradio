#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ArduinoJson.hpp"
#include "links.hpp"

namespace mrover::config {

enum class Role : std::uint8_t { base, rover };

struct Net {
    std::uint32_t ip = 0;
    std::uint32_t mask = 0;
};

struct Halow {
    SubBand sub_band = SubBand::mid;
    std::int32_t bw_mhz = 0;
    std::int32_t tx_power_dbm = 0;
    std::optional<std::int32_t> mcs;
};

struct Wifi {
    std::int32_t channel = 0;
    std::int32_t bw_mhz = 0;
    std::int32_t tx_power_dbm = 0;
};

enum class Priority : std::uint8_t { low, medium, high };

struct PortRule {
    Priority priority = Priority::low;
    std::uint16_t port_begin = 0;
    std::uint16_t port_end = 0;
};

// a full list must fit one POST body
constexpr std::size_t MAX_PORT_RULES = 16;

struct Config {
    Role role = Role::base;
    Net net;
    Halow halow;
    Wifi wifi_2_4;
    Wifi wifi_5;
    WifiBand wifi_band = WifiBand::ghz5;
    TunnelLink tunnel_link = TunnelLink::wifi;
    // a port in several ranges takes the highest priority, and any other port is low
    std::vector<PortRule> port_rules;
};

struct ApiError {
    int status = 500;
    std::string code;
    std::string field;
    std::string reason;
};

struct Change {
    Config config;
    std::optional<Link> retuned_link;
    std::string retuned_field;
    bool tunnel_link_changed = false;
    bool wifi_band_changed = false;

    bool shared() const {
        return retuned_link.has_value() || tunnel_link_changed || wifi_band_changed;
    }
};

std::unexpected<ApiError> make_error(int status, std::string_view code,
                                     std::string_view field, std::string_view reason);

// call before the radios start
void init();
// copies, since the control task commits while other tasks read
Config current();
Role boot_role();

[[nodiscard]] std::optional<ApiError> plan_patch(std::string_view body, Change &change);
// skips the link rules, the sender already checked them
[[nodiscard]] std::optional<ApiError> plan_peer_patch(std::string_view body, Change &change);
std::string peer_patch(const Change &change);
// the base resends this so a sync that lost its ack still converges
std::string shared_patch();
// only the control task commits
[[nodiscard]] bool commit(Change change);

void write_json(ArduinoJson::JsonVariant out, const Config &config);
std::optional<std::uint32_t> parse_ipv4(std::string_view text);
std::string format_ipv4(std::uint32_t address);
std::string_view role_name(Role role);
std::string_view sub_band_name(SubBand sub_band);
std::string_view tunnel_link_name(TunnelLink link);
std::string_view wifi_band_name(WifiBand band);

} // namespace mrover::config
