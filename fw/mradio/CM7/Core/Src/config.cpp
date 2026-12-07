#include "config.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <span>
#include <utility>

#include "cmsis_os2.h"
#include "link_status.hpp"
#include "mutex_lock.hpp"
#include "storage.hpp"

namespace mrover::config {
namespace {

using ArduinoJson::JsonObjectConst;
using ArduinoJson::JsonVariantConst;
template <typename T>
using ApiResult = std::expected<T, ApiError>;

// FCC limits
constexpr std::int32_t TX_POWER_MIN_DBM = 0;
constexpr std::int32_t TX_POWER_MAX_DBM = 30;

struct ChannelLimits {
    std::int32_t channel;
    std::int32_t max_bw_mhz;
    std::int32_t max_tx_power_dbm;
};

constexpr std::array<ChannelLimits, 11> WIFI_2_4_CHANNELS{{
    {1, 40, 30},
    {2, 40, 30},
    {3, 40, 30},
    {4, 40, 30},
    {5, 40, 30},
    {6, 40, 30},
    {7, 40, 30},
    {8, 40, 30},
    {9, 40, 30},
    {10, 40, 30},
    {11, 40, 30},
}};

constexpr std::array<ChannelLimits, 25> WIFI_5_CHANNELS{{
    {36, 80, 24},  {40, 80, 24},  {44, 80, 24},  {48, 80, 24},  {52, 80, 24},
    {56, 80, 24},  {60, 80, 24},  {64, 80, 24},  {100, 80, 24}, {104, 80, 24},
    {108, 80, 24}, {112, 80, 24}, {116, 80, 24}, {120, 80, 24}, {124, 80, 24},
    {128, 80, 24}, {132, 80, 24}, {136, 80, 24}, {140, 80, 24}, {144, 80, 24},
    {149, 80, 30}, {153, 80, 30}, {157, 80, 30}, {161, 80, 30}, {165, 20, 30},
}};

constexpr std::uint32_t ipv4(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
    return (a << 24) | (b << 16) | (c << 8) | d;
}

#define TRY_READ(name, expr)                                                                       \
    auto name = (expr);                                                                            \
    if (!name)                                                                                     \
    return std::unexpected(name.error())

constexpr Role FACTORY_ROLE = HALOW_DEFAULT_ROLE_AP != 0 ? Role::base : Role::rover;
const Config DEFAULT_CONFIG{
    .role = FACTORY_ROLE,
    .net = {.ip = ipv4(192, 168, 1, FACTORY_ROLE == Role::base ? 10 : 11),
            .mask = ipv4(255, 255, 255, 0)},
    .halow = {.sub_band = static_cast<SubBand>(HALOW_SUB_BAND_INDEX),
              .bw_mhz = HALOW_BW_MHZ,
              .tx_power_dbm = HALOW_TX_POWER_DBM != 0 ? HALOW_TX_POWER_DBM : TX_POWER_MAX_DBM,
              .mcs = std::nullopt}, // TODO: Should chop this from the config if the module is
                                    // choosing it A: but you could also override MCS, for testing
                                    // it was set to auto, could chop as this as a config -kevin
    .wifi_2_4 = {.channel = 6, .bw_mhz = 20, .tx_power_dbm = 20},
    .wifi_5 = {.channel = 149, .bw_mhz = 80, .tx_power_dbm = 20},
};
// only the control task writes these, and it reads them without the lock
Config current_config = DEFAULT_CONFIG;
osMutexId_t current_mutex = nullptr;
Role booted_role =
    FACTORY_ROLE; // TODO: Why not just use the default config for this. It is never read
// A: yes its read, FACTORY_ROLE should be removed tho

std::string field_path(std::string_view parent, std::string_view key) {
    std::string path{parent};
    if (!path.empty()) {
        path += '.';
    }
    path += key;
    return path;
}

ApiResult<std::int32_t> read_int(JsonVariantConst value, std::string_view path) {
    if (value.is<std::int32_t>()) {
        return value.as<std::int32_t>();
    }
    if (value.is<std::int64_t>() || value.is<std::uint64_t>()) {
        return make_error(400, "out_of_range", path, "integer does not fit in 32 bits");
    }
    return make_error(400, "bad_type", path, "expected an integer");
}

bool printable_ascii(std::string_view text) { // TODO: is this fxn really needed A: could remove, i
                                              // just think its convenient -kevin
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c <= 0x7e; });
}

ApiResult<std::string_view> read_string(JsonVariantConst value, std::string_view path) {
    if (!value.is<std::string_view>()) {
        return make_error(400, "bad_type", path, "expected a string");
    }
    const auto text = value.as<std::string_view>();
    if (!printable_ascii(text)) {
        return make_error(400, "out_of_range", path, "string not printable ASCII");
    }
    return text;
}

ApiResult<std::uint32_t> read_ipv4(JsonVariantConst value, std::string_view path) {
    TRY_READ(text, read_string(value, path));

    const auto address = parse_ipv4(*text);
    if (!address) {
        return make_error(400, "out_of_range", path, "expected a dotted IPv4 address");
    }
    return *address;
}

ApiResult<JsonObjectConst> read_object(JsonVariantConst value, std::string_view path,
                                       std::span<const std::string_view> fields) {
    if (!value.is<JsonObjectConst>()) {
        return make_error(400, "bad_type", path, "expected an object");
    }
    const auto object = value.as<JsonObjectConst>();
    for (const ArduinoJson::JsonPairConst member : object) {
        const std::string_view name{member.key().c_str(), member.key().size()};
        if (!printable_ascii(name)) {
            return make_error(400, "unknown_field", path, "field name not printable ASCII");
        }
        if (!std::ranges::contains(fields, name)) {
            return make_error(400, "unknown_field", field_path(path, name), "");
        }
    }
    return object;
}

template <typename T, typename Reader>
ApiResult<T> read_member(JsonObjectConst object, std::string_view parent_path,
                         std::string_view name, const T &previous, Reader &&read) {
    const JsonVariantConst value = object[name];
    if (value.isUnbound()) {
        return previous;
    }
    return read(value, field_path(parent_path, name));
}

// TODO: Why not just store and read the SubBand as and int?
// will allow us to nuke this fxn and all of the conversions
ApiResult<SubBand> read_sub_band(JsonVariantConst value, std::string_view path) {
    TRY_READ(text, read_string(value, path));
    for (const SubBand sub_band : {SubBand::low, SubBand::mid, SubBand::high}) {
        if (*text == sub_band_name(sub_band)) {
            return sub_band;
        }
    }
    return make_error(400, "out_of_range", path, "expected \"low\", \"mid\" or \"high\"");
}

ApiResult<TunnelLink> read_tunnel_link(JsonVariantConst value, std::string_view path) {
    TRY_READ(text, read_string(value, path));
    for (const TunnelLink link : {TunnelLink::halow, TunnelLink::wifi}) {
        if (*text == tunnel_link_name(link)) {
            return link;
        }
    }
    return make_error(400, "out_of_range", path, "expected \"halow\" or \"wifi\"");
}

ApiResult<WifiBand> read_wifi_band(JsonVariantConst value, std::string_view path) {
    TRY_READ(text, read_string(value, path));
    for (const WifiBand band : {WifiBand::ghz2_4, WifiBand::ghz5}) {
        if (text == wifi_band_name(band)) {
            return band;
        }
    }
    return make_error(400, "out_of_range", path, "expected \"2.4\" or \"5\"");
}

std::string_view
priority_name(Priority priority) { // TDOO: this seems redundant with the previous sub_band_name
                                   // stuff - just store ints on disk and convert to enums
    switch (priority) {
    case Priority::low:
        return "low";
    case Priority::medium:
        return "medium";
    case Priority::high:
        return "high";
    }
    std::unreachable();
}

ApiResult<Priority> read_priority(JsonVariantConst parent, std::string_view parent_path,
                                  std::string_view name) {
    const std::string path = field_path(parent_path, name);
    TRY_READ(text, read_string(parent[name], path));
    for (const Priority priority : {Priority::low, Priority::medium, Priority::high}) {
        if (text == priority_name(priority)) {
            return priority;
        }
    }
    return make_error(400, "out_of_range", path, "expected \"low\", \"medium\" or \"high\"");
}

ApiResult<std::uint16_t> read_port(JsonVariantConst parent, std::string_view parent_path,
                                   std::string_view name) {
    // TODO: think about trying to remove this code duplication from all these functions
    const std::string path = field_path(parent_path, name);
    TRY_READ(port, read_int(parent[name], path));
    if (*port < 1 || *port > 65535) {
        return make_error(400, "out_of_range", path, "expected 1 to 65535");
    }
    return static_cast<std::uint16_t>(*port);
}

ApiResult<PortRule> read_port_rule(JsonVariantConst value, std::string_view path) {
    constexpr std::array<std::string_view, 3> fields{"priority", "port_begin", "port_end"};
    TRY_READ(object, read_object(value, path, fields));
    if ((*object)["priority"].isUnbound()) {
        return make_error(400, "missing_field", field_path(path, "priority"), "");
    }
    if ((*object)["port_begin"].isUnbound()) {
        return make_error(400, "missing_field", field_path(path, "port_begin"), "");
    }
    if ((*object)["port_end"].isUnbound()) {
        return make_error(400, "missing_field", field_path(path, "port_end"), "");
    }

    TRY_READ(priority, read_priority(value, path, "priority"));
    TRY_READ(port_begin, read_port(value, path, "port_begin"));
    TRY_READ(port_end, read_port(value, path, "port_end"));

    if (*port_end < *port_begin) {
        return make_error(400, "out_of_range", field_path(path, "port_end"), "below port_begin");
    }

    return PortRule{
        .priority = *priority,
        .port_begin = *port_begin,
        .port_end = *port_end,
    };
}

// a patch replaces the whole list
ApiResult<std::vector<PortRule>> read_port_rules(JsonVariantConst value, std::string_view path) {
    if (!value.is<ArduinoJson::JsonArrayConst>()) {
        return make_error(400, "bad_type", path, "expected an array");
    }
    const auto entries = value.as<ArduinoJson::JsonArrayConst>();
    if (entries.size() > MAX_PORT_RULES) {
        return make_error(400, "out_of_range", path,
                          "expected at most " + std::to_string(MAX_PORT_RULES) + " rules");
    }
    std::vector<PortRule> rules(entries.size());
    for (std::size_t index = 0; index < rules.size(); ++index) {
        TRY_READ(rule, read_port_rule(entries[index], field_path(path, std::to_string(index))));
        rules[index] = *rule;
    }
    return rules;
}

ApiResult<Net> read_net(JsonVariantConst value, std::string_view path, const Net &previous) {
    if (value.isUnbound()) {
        return previous;
    }
    constexpr std::array<std::string_view, 2> fields{"ip", "mask"};
    TRY_READ(object, read_object(value, path, fields));
    TRY_READ(ip, read_member(*object, path, "ip", previous.ip, read_ipv4));
    TRY_READ(mask, read_member(*object, path, "mask", previous.mask, read_ipv4));
    return Net{.ip = *ip, .mask = *mask};
}

ApiResult<Halow> read_halow(JsonVariantConst value, std::string_view path, const Halow &previous) {
    if (value.isUnbound()) {
        return previous;
    }
    constexpr std::array<std::string_view, 4> fields{"sub_band", "bw_mhz", "tx_power_dbm", "mcs"};
    TRY_READ(object, read_object(value, path, fields));
    TRY_READ(sub_band, read_member(*object, path, "sub_band", previous.sub_band, read_sub_band));
    TRY_READ(bw, read_member(*object, path, "bw_mhz", previous.bw_mhz, read_int));
    TRY_READ(pwr, read_member(*object, path, "tx_power_dbm", previous.tx_power_dbm, read_int));

    std::optional<std::int32_t> mcs;
    if ((*object)["mcs"].isUnbound()) {
        mcs = previous.mcs;
    }
    else if (!(*object)["mcs"].isNull()) {
        TRY_READ(mcs_read, read_int((*object)["mcs"], field_path(path, "mcs")));
        mcs = *mcs_read;
    }

    return Halow{.sub_band = *sub_band, .bw_mhz = *bw, .tx_power_dbm = *pwr, .mcs = mcs};
}

ApiResult<Wifi> read_wifi(JsonVariantConst value, std::string_view path, const Wifi &previous) {
    if (value.isUnbound()) {
        return previous;
    }
    constexpr std::array<std::string_view, 3> fields{"channel", "bw_mhz", "tx_power_dbm"};
    TRY_READ(object, read_object(value, path, fields));
    TRY_READ(channel, read_member(*object, path, "channel", previous.channel, read_int));
    TRY_READ(bw, read_member(*object, path, "bw_mhz", previous.bw_mhz, read_int));
    TRY_READ(pwr, read_member(*object, path, "tx_power_dbm", previous.tx_power_dbm, read_int));

    return Wifi{.channel = *channel, .bw_mhz = *bw, .tx_power_dbm = *pwr};
}

ApiResult<Config> read_patch(JsonVariantConst root, const Config &previous) {
    constexpr std::array<std::string_view, 8> fields{
        "role", "net", "halow", "wifi_2_4", "wifi_5", "wifi_band", "tunnel_link", "port_rules",
    };
    TRY_READ(object, read_object(root, "", fields));
    TRY_READ(role_text, read_member(*object, "", "role", role_name(previous.role), read_string));
    Role role;
    if (role_text == "base") {
        role = Role::base;
    }
    else if (role_text == "rover") {
        role = Role::rover;
    }
    else {
        return make_error(400, "out_of_range", "role", "expected \"base\" or \"rover\"");
    }

    TRY_READ(net, read_net((*object)["net"], "net", previous.net));
    TRY_READ(halow, read_halow((*object)["halow"], "halow", previous.halow));
    TRY_READ(wifi_2_4, read_wifi((*object)["wifi_2_4"], "wifi_2_4", previous.wifi_2_4));
    TRY_READ(wifi_5, read_wifi((*object)["wifi_5"], "wifi_5", previous.wifi_5));
    TRY_READ(wifi_band, read_member(*object, "", "wifi_band", previous.wifi_band, read_wifi_band));
    TRY_READ(tunnel_link,
             read_member(*object, "", "tunnel_link", previous.tunnel_link, read_tunnel_link));
    TRY_READ(port_rules,
             read_member(*object, "", "port_rules", previous.port_rules, read_port_rules));

    return Config{
        .role = role,
        .net = *net,
        .halow = *halow,
        .wifi_2_4 = *wifi_2_4,
        .wifi_5 = *wifi_5,
        .wifi_band = *wifi_band,
        .tunnel_link = *tunnel_link,
        .port_rules = std::move(*port_rules),
    };
}

std::optional<ApiError> validate_net(const Net &net) {
    const std::uint32_t host_bits = ~net.mask;
    const bool contiguous = (host_bits & (host_bits + 1)) == 0;
    const int prefix_length = std::popcount(net.mask);
    if (!contiguous || prefix_length < 8 || prefix_length > 30) {
        return make_error(400, "out_of_range", "net.mask", "expected a contiguous /8 to /30 mask")
            .error();
    }
    const std::uint32_t first_octet = net.ip >> 24;
    const std::uint32_t host = net.ip & host_bits;
    if (first_octet == 0 || first_octet == 127 || first_octet >= 224 || host == 0 ||
        host == host_bits) {
        return make_error(400, "out_of_range", "net.ip", "not a usable host address for the mask")
            .error();
    }
    return std::nullopt;
}

std::optional<ApiError> validate_halow(const Halow &halow) {
    if (!std::ranges::contains(std::array{1, 2, 4, 8}, halow.bw_mhz)) {
        return make_error(400, "out_of_range", "halow.bw_mhz", "expected 1, 2, 4 or 8").error();
    }
    if (halow.tx_power_dbm < TX_POWER_MIN_DBM || halow.tx_power_dbm > TX_POWER_MAX_DBM) {
        return make_error(400, "out_of_range", "halow.tx_power_dbm",
                          "expected " + std::to_string(TX_POWER_MIN_DBM) + " to " +
                              std::to_string(TX_POWER_MAX_DBM))
            .error();
    }
    if (halow.mcs && (*halow.mcs < 0 || *halow.mcs > 7)) { // TODO: nuke mcs A: yeah probably fine
        return make_error(400, "out_of_range", "halow.mcs", "expected 0 to 7 or null").error();
    }
    return std::nullopt;
}

// TODO: Can template, also why not just make an operator== and check that prev != new
bool retuned(const Halow &halow, const Halow &previous) {
    return halow.sub_band != previous.sub_band || halow.bw_mhz != previous.bw_mhz;
}

bool retuned(const Wifi &wifi, const Wifi &previous) {
    return wifi.channel != previous.channel || wifi.bw_mhz != previous.bw_mhz;
}

std::string retuned_field(const Halow &halow, const Halow &previous) {
    return halow.sub_band != previous.sub_band ? "halow.sub_band" : "halow.bw_mhz";
}

std::string retuned_field(std::string_view section, const Wifi &wifi, const Wifi &previous) {
    return field_path(section, wifi.channel != previous.channel ? "channel" : "bw_mhz");
}

std::optional<ApiError> validate_wifi(std::string_view section, const Wifi &wifi,
                                      std::span<const ChannelLimits> band) {
    const auto limits = std::ranges::find(band, wifi.channel, &ChannelLimits::channel);
    if (limits == band.end()) {
        return make_error(400, "out_of_range", field_path(section, "channel"),
                          "not a US channel for the band")
            .error();
    }
    if (!std::ranges::contains(std::array{20, 40, 80}, wifi.bw_mhz) ||
        wifi.bw_mhz > limits->max_bw_mhz) {
        return make_error(400, "out_of_range", field_path(section, "bw_mhz"),
                          "width not available on the channel")
            .error();
    }
    if (wifi.tx_power_dbm < TX_POWER_MIN_DBM || wifi.tx_power_dbm > limits->max_tx_power_dbm) {
        return make_error(400, "out_of_range", field_path(section, "tx_power_dbm"),
                          "expected " + std::to_string(TX_POWER_MIN_DBM) + " to " +
                              std::to_string(limits->max_tx_power_dbm))
            .error();
    }
    return std::nullopt;
}

bool other_link_up(Link retuned_link) {
    const auto links = {Link::halow, Link::wifi_2_4, Link::wifi_5};
    return std::any_of(links.begin(), links.end(), [retuned_link](Link link) {
        return link != retuned_link && link_status::snapshot(link).up;
    });
}

// parses body and checks every field
ApiResult<Config> read_valid_patch(std::string_view body) {
    ArduinoJson::JsonDocument patch;
    const ArduinoJson::DeserializationError parse_error = deserializeJson(patch, body);
    if (parse_error == ArduinoJson::DeserializationError::NoMemory) {
        return make_error(500, "internal", "", "out of memory");
    }
    if (parse_error || !patch.is<JsonObjectConst>()) {
        return make_error(400, "bad_json", "", "body must be one JSON object");
    }

    TRY_READ(candidate, read_patch(patch.as<JsonVariantConst>(), current_config));

    if (auto error = validate_net(candidate->net)) {
        return std::unexpected(*error);
    }
    if (auto error = validate_halow(candidate->halow)) {
        return std::unexpected(*error);
    }
    if (auto error = validate_wifi("wifi_2_4", candidate->wifi_2_4, WIFI_2_4_CHANNELS)) {
        return std::unexpected(*error);
    }
    if (auto error = validate_wifi("wifi_5", candidate->wifi_5, WIFI_5_CHANNELS)) {
        return std::unexpected(*error);
    }
    return candidate;
}

void make_current(Config candidate) {
    const MutexLock lock{current_mutex};
    current_config = std::move(candidate);
}

void find_shared_changes(
    Change &change, const Config &previous) { // TODO: Why do we care to check if things changed?
                                              // ALSO pls pls pls change the name "tuning"
    // A: we care if its a shared change because a shared change needs the other radio's cooperation
    // we disallow shared changes under certain conditions, for example only one link is up -kevin
    const Config &candidate = change.config;
    change.tunnel_link_changed = candidate.tunnel_link != previous.tunnel_link;
    change.wifi_band_changed = candidate.wifi_band != previous.wifi_band;
    if (retuned(candidate.halow, previous.halow)) {
        change.retuned_link = Link::halow;
        change.retuned_field = retuned_field(candidate.halow, previous.halow);
    }
    else if (retuned(candidate.wifi_2_4, previous.wifi_2_4)) {
        change.retuned_link = Link::wifi_2_4;
        change.retuned_field = retuned_field("wifi_2_4", candidate.wifi_2_4, previous.wifi_2_4);
    }
    else if (retuned(candidate.wifi_5, previous.wifi_5)) {
        change.retuned_link = Link::wifi_5;
        change.retuned_field = retuned_field("wifi_5", candidate.wifi_5, previous.wifi_5);
    }
}

void write_tuning(ArduinoJson::JsonDocument &document, const Config &config, Link link) {
    switch (link) {
    case Link::halow:
        document["halow"]["sub_band"] = sub_band_name(config.halow.sub_band);
        document["halow"]["bw_mhz"] = config.halow.bw_mhz;
        break;
    case Link::wifi_2_4:
        document["wifi_2_4"]["channel"] = config.wifi_2_4.channel;
        document["wifi_2_4"]["bw_mhz"] = config.wifi_2_4.bw_mhz;
        break;
    case Link::wifi_5:
        document["wifi_5"]["channel"] = config.wifi_5.channel;
        document["wifi_5"]["bw_mhz"] = config.wifi_5.bw_mhz;
        break;
    }
}

std::string stored_json(const Config &config) {
    ArduinoJson::JsonDocument document;
    write_json(document.to<ArduinoJson::JsonVariant>(), config);
    std::string json;
    serializeJson(document, json);
    return json;
}

} // namespace

std::unexpected<ApiError>
make_error(int status, std::string_view code, std::string_view field,
           std::string_view reason) { // TODO: Necessity question? A: string view to string -kevin
    return std::unexpected(ApiError{.status = status,
                                    .code = std::string{code},
                                    .field = std::string{field},
                                    .reason = std::string{reason}});
}

void init() {
    current_mutex = osMutexNew(nullptr);
    if (const auto stored = storage::load()) {
        auto config = read_valid_patch(*stored);
        if (!config) {
            std::printf("config: saved config rejected at %s, using defaults\n",
                        config.error().field.c_str());
        }
        else {
            make_current(std::move(*config));
        }
    }
    booted_role = current_config.role;
}

Config current() {
    const MutexLock lock{current_mutex};
    return current_config;
}

Role boot_role() { return booted_role; }

std::optional<ApiError> plan_patch(std::string_view body, Change &change) {
    const Config &previous = current_config;
    auto config = read_valid_patch(body);
    if (!config) {
        return config.error();
    }
    change.config = *config;
    const int retuned_count = int{retuned(change.config.halow, previous.halow)} +
                              int{retuned(change.config.wifi_2_4, previous.wifi_2_4)} +
                              int{retuned(change.config.wifi_5, previous.wifi_5)} +
                              int{change.config.wifi_band != previous.wifi_band};
    if (retuned_count > 1) {
        return make_error(400, "multiple_links_changed", "", "retune one link at a time").error();
    }
    find_shared_changes(change, previous);
    if (change.retuned_link && !other_link_up(*change.retuned_link)) {
        return make_error(409, "other_link_down", change.retuned_field, "no other link is up")
            .error();
    }
    if (change.wifi_band_changed && !other_link_up(wifi_link(previous.wifi_band))) {
        return make_error(409, "other_link_down", "wifi_band", "no other link is up").error();
    }
    return std::nullopt;
}

std::optional<ApiError> plan_peer_patch(std::string_view body, Change &change) {
    auto config = read_valid_patch(body);
    if (!config) {
        return config.error();
    }
    change.config = *config;
    find_shared_changes(change, current_config);
    return std::nullopt;
}

std::string peer_patch(const Change &change) {
    ArduinoJson::JsonDocument document;
    if (change.retuned_link) {
        write_tuning(document, change.config, *change.retuned_link);
    }
    if (change.tunnel_link_changed) {
        document["tunnel_link"] = tunnel_link_name(change.config.tunnel_link);
    }
    if (change.wifi_band_changed) {
        document["wifi_band"] = wifi_band_name(change.config.wifi_band);
    }
    std::string json;
    serializeJson(document, json);
    return json;
}

std::string shared_patch() {
    const Config config = current();
    ArduinoJson::JsonDocument document;
    for (const Link link : {Link::halow, Link::wifi_2_4, Link::wifi_5}) {
        write_tuning(document, config, link);
    }
    document["tunnel_link"] = tunnel_link_name(config.tunnel_link);
    document["wifi_band"] = wifi_band_name(config.wifi_band);
    std::string json;
    serializeJson(document, json);
    return json;
}

bool commit(Change change) {
    if (!storage::save(stored_json(change.config))) {
        return false;
    }
    make_current(std::move(change.config));
    return true;
}

std::optional<std::uint32_t> parse_ipv4(std::string_view text) {
    std::uint32_t address = 0;
    const char *cursor = text.data();
    const char *const end = text.data() + text.size();
    for (int octet_index = 0; octet_index < 4; ++octet_index) {
        if (octet_index > 0) {
            if (cursor == end || *cursor != '.') {
                return std::nullopt;
            }
            ++cursor;
        }
        if (cursor == end || *cursor < '0' || *cursor > '9') {
            return std::nullopt;
        }
        unsigned octet = 0;
        const auto [octet_end, error] = std::from_chars(cursor, end, octet);
        if (error != std::errc{} || octet > 255 || octet_end - cursor > 3) {
            return std::nullopt;
        }
        address = (address << 8) | octet;
        cursor = octet_end;
    }
    if (cursor != end) {
        return std::nullopt;
    }
    return address;
}

std::string format_ipv4(std::uint32_t address) {
    std::string text(15, '\0');
    const int length = std::snprintf(
        text.data(), text.size() + 1, "%u.%u.%u.%u", static_cast<unsigned>((address >> 24) & 0xff),
        static_cast<unsigned>((address >> 16) & 0xff), static_cast<unsigned>((address >> 8) & 0xff),
        static_cast<unsigned>(address & 0xff));
    text.resize(static_cast<std::size_t>(length));
    return text;
}

std::string_view role_name(Role role) {
    return role == Role::base ? "base" : "rover";
} // TODO: lowkey could chop like all of these enum to string things, use a radio button instead A:
  // i'm not sure i get what you mean -kevin

std::string_view sub_band_name(SubBand sub_band) {
    switch (sub_band) {
    case SubBand::low:
        return "low";
    case SubBand::mid:
        return "mid";
    case SubBand::high:
        return "high";
    }
    std::unreachable();
}

std::string_view tunnel_link_name(TunnelLink link) {
    return link == TunnelLink::halow ? "halow" : "wifi";
}

std::string_view wifi_band_name(WifiBand band) { return band == WifiBand::ghz2_4 ? "2.4" : "5"; }

void write_json(ArduinoJson::JsonVariant out, const Config &config) {
    out["role"] = role_name(config.role);
    out["net"]["ip"] = format_ipv4(config.net.ip);
    out["net"]["mask"] = format_ipv4(config.net.mask);
    out["halow"]["sub_band"] = sub_band_name(config.halow.sub_band);
    out["halow"]["bw_mhz"] = config.halow.bw_mhz;
    out["halow"]["tx_power_dbm"] = config.halow.tx_power_dbm;
    if (config.halow.mcs) {
        out["halow"]["mcs"] = *config.halow.mcs;
    }
    else {
        out["halow"]["mcs"] = nullptr;
    }
    for (const auto &[section, wifi] :
         {std::pair{"wifi_2_4", config.wifi_2_4}, std::pair{"wifi_5", config.wifi_5}}) {
        out[section]["channel"] = wifi.channel;
        out[section]["bw_mhz"] = wifi.bw_mhz;
        out[section]["tx_power_dbm"] = wifi.tx_power_dbm;
    }
    out["wifi_band"] = wifi_band_name(config.wifi_band);
    out["tunnel_link"] = tunnel_link_name(config.tunnel_link);
    const auto rules = out["port_rules"].to<ArduinoJson::JsonArray>();
    for (const PortRule &rule : config.port_rules) {
        const auto entry = rules.add<ArduinoJson::JsonObject>();
        entry["priority"] = priority_name(rule.priority);
        entry["port_begin"] = rule.port_begin;
        entry["port_end"] = rule.port_end;
    }
}

} // namespace mrover::config
