#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ArduinoJson.hpp"
#include "PortRule.hpp"
#include "link_status.hpp"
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
};

struct Wifi {
    std::int32_t channel = 0;
    std::int32_t bw_mhz = 0;
    std::int32_t tx_power_dbm = 0;
};

struct Config {
    Role role = Role::base;
    Net net;
    Halow halow;
    Wifi wifi_2_4;
    Wifi wifi_5;
    WifiBand wifi_band = WifiBand::ghz5;
    // a port in several ranges takes the highest priority, and any other port is low
    std::vector<PortRule> port_rules;
};

// Error struct for web GUI
struct ApiError {
    int status = 500;
    std::string code;
    std::string field;
    std::string reason;
};

// Struct for changing a link via the GUI
struct Change {
    Config config; // Config for the new link
    std::optional<Link> retuned_link; // The new link
    std::string retuned_field; // What field changed, can only edit one at a time
    bool wifi_band_changed = false;

    bool shared() const { return retuned_link.has_value() || wifi_band_changed; }
};

// Construct error
ApiError make_error(int status, std::string_view code, std::string_view field,
                    std::string_view reason);

//  Return error as std::unexpected
std::unexpected<ApiError> fail(int status, std::string_view code, std::string_view field,
                               std::string_view reason);

// names used in json for enum types
template <typename Enum>
inline constexpr std::array<std::string_view, 0> enum_names{};

template <>
inline constexpr std::array<std::string_view, 2> enum_names<WifiBand>{"2.4", "5"};

template <>
inline constexpr std::array<std::string_view, 2> enum_names<Role>{"base", "rover"};

template <>
inline constexpr std::array<std::string_view, 2> enum_names<TunnelLink>{"halow", "wifi"};

template <>
inline constexpr std::array<std::string_view, 3> enum_names<SubBand>{"low", "mid", "high"};

template <>
inline constexpr std::array<std::string_view, 3> enum_names<PacketPriority>{"low", "medium",
                                                                            "high"};

template <>
inline constexpr std::array<std::string_view, 3> enum_names<link_status::State>{
    "down", "associating", "up"};

template <typename Enum>
std::string_view enum_to_name(Enum val) {
    return enum_names<Enum>[static_cast<size_t>(val)];
}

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

} // namespace mrover::config
