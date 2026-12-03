#include "config.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <initializer_list>
#include <utility>

#include "cmsis_os2.h"
#include "link_status.hpp"
#include "mutex_lock.hpp"
#include "storage.hpp"

namespace mrover::config {
namespace {

using ArduinoJson::JsonObjectConst;
using ArduinoJson::JsonVariantConst;

// FCC limits
constexpr std::int32_t TX_POWER_MIN_DBM = 0;
constexpr std::int32_t TX_POWER_MAX_DBM = 30;
constexpr std::int32_t UNII_1_2_TX_POWER_MAX_DBM = 24;
constexpr std::int32_t LAST_UNII_2_CHANNEL = 144;

constexpr std::string_view DEFAULT_PASSPHRASE = "12345678";

constexpr std::uint32_t ipv4(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
    return (a << 24) | (b << 16) | (c << 8) | d;
}

constexpr Role FACTORY_ROLE = HALOW_DEFAULT_ROLE_AP != 0 ? Role::base : Role::rover;
const Config DEFAULT_CONFIG{
    .role = FACTORY_ROLE,
    .net = {.ip = ipv4(192, 168, 1, FACTORY_ROLE == Role::base ? 10 : 11),
            .mask = ipv4(255, 255, 255, 0)},
    .passphrase_set = false,
    .halow = {.sub_band = static_cast<SubBand>(HALOW_SUB_BAND_INDEX),
              .bw_mhz = HALOW_BW_MHZ,
              .tx_power_dbm = HALOW_TX_POWER_DBM != 0 ? HALOW_TX_POWER_DBM : TX_POWER_MAX_DBM,
              .mcs = std::nullopt},
    .wifi_2_4 = {.channel = 6, .bw_mhz = 20, .tx_power_dbm = 20},
    .wifi_5 = {.channel = 149, .bw_mhz = 80, .tx_power_dbm = 20},
};
// only the control task writes these, and it reads them without the lock
Config current_config = DEFAULT_CONFIG;
std::string current_passphrase;
osMutexId_t current_mutex = nullptr;
Role booted_role = FACTORY_ROLE;

std::string field_path(std::string_view parent, std::string_view key) {
    std::string path{parent};
    if (!path.empty()) {
        path += '.';
    }
    path += key;
    return path;
}

std::optional<ApiError> read_int(JsonVariantConst value, std::string_view path, std::int32_t &out) {
    if (value.is<std::int32_t>()) {
        out = value.as<std::int32_t>();
        return std::nullopt;
    }
    if (value.is<std::int64_t>() || value.is<std::uint64_t>()) {
        return make_error(400, "out_of_range", path, "integer does not fit in 32 bits");
    }
    return make_error(400, "bad_type", path, "expected an integer");
}

std::optional<ApiError> read_bool(JsonVariantConst value, std::string_view path, bool &out) {
    if (!value.is<bool>()) {
        return make_error(400, "bad_type", path, "expected a boolean");
    }
    out = value.as<bool>();
    return std::nullopt;
}

bool printable_ascii(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c <= 0x7e; });
}

std::optional<ApiError> read_string(JsonVariantConst value, std::string_view path,
                                    std::string_view &out) {
    if (!value.is<std::string_view>()) {
        return make_error(400, "bad_type", path, "expected a string");
    }
    const auto text = value.as<std::string_view>();
    if (!printable_ascii(text)) {
        return make_error(400, "out_of_range", path, "string not printable ASCII");
    }
    out = text;
    return std::nullopt;
}

std::optional<ApiError> read_ipv4(JsonVariantConst value, std::string_view path,
                                  std::uint32_t &out) {
    std::string_view text;
    if (auto error = read_string(value, path, text)) {
        return error;
    }
    const auto address = parse_ipv4(text);
    if (!address) {
        return make_error(400, "out_of_range", path, "expected a dotted IPv4 address");
    }
    out = *address;
    return std::nullopt;
}

template <typename FieldReader>
std::optional<ApiError> read_object(JsonVariantConst value, std::string_view path,
                                    FieldReader &&read_field) {
    if (!value.is<JsonObjectConst>()) {
        return make_error(400, "bad_type", path, "expected an object");
    }
    for (const ArduinoJson::JsonPairConst member : value.as<JsonObjectConst>()) {
        const std::string_view name{member.key().c_str(), member.key().size()};
        // errors echo the key, and the serializer writes control characters raw
        if (!printable_ascii(name)) {
            return make_error(400, "unknown_field", path, "field name not printable ASCII");
        }
        if (auto error = read_field(name, member.value(), field_path(path, name))) {
            return error;
        }
    }
    return std::nullopt;
}

std::optional<ApiError> read_sub_band(JsonVariantConst value, std::string_view path, SubBand &out) {
    std::string_view text;
    if (auto error = read_string(value, path, text)) {
        return error;
    }
    for (const SubBand sub_band : {SubBand::low, SubBand::mid, SubBand::high}) {
        if (text == sub_band_name(sub_band)) {
            out = sub_band;
            return std::nullopt;
        }
    }
    return make_error(400, "out_of_range", path, "expected \"low\", \"mid\" or \"high\"");
}

ApiError unknown_field(std::string_view path) { return make_error(400, "unknown_field", path, ""); }

std::string_view priority_name(Priority priority) {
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

std::optional<ApiError> read_priority(JsonVariantConst value, std::string_view path,
                                      Priority &out) {
    std::string_view text;
    if (auto error = read_string(value, path, text)) {
        return error;
    }
    for (const Priority priority : {Priority::low, Priority::medium, Priority::high}) {
        if (text == priority_name(priority)) {
            out = priority;
            return std::nullopt;
        }
    }
    return make_error(400, "out_of_range", path, "expected \"low\", \"medium\" or \"high\"");
}

std::optional<ApiError> read_port(JsonVariantConst value, std::string_view path,
                                  std::uint16_t &out) {
    std::int32_t port = 0;
    if (auto error = read_int(value, path, port)) {
        return error;
    }
    if (port < 1 || port > 65535) {
        return make_error(400, "out_of_range", path, "expected 1 to 65535");
    }
    out = static_cast<std::uint16_t>(port);
    return std::nullopt;
}

std::optional<ApiError> read_port_rule(JsonVariantConst value, std::string_view path,
                                       PortRule &rule) {
    bool has_priority = false;
    bool has_port_begin = false;
    bool has_port_end = false;
    const auto read_field = [&](std::string_view name, JsonVariantConst field,
                                std::string_view field_path) -> std::optional<ApiError> {
        if (name == "priority") {
            has_priority = true;
            return read_priority(field, field_path, rule.priority);
        }
        if (name == "port_begin") {
            has_port_begin = true;
            return read_port(field, field_path, rule.port_begin);
        }
        if (name == "port_end") {
            has_port_end = true;
            return read_port(field, field_path, rule.port_end);
        }
        return unknown_field(field_path);
    };
    if (auto error = read_object(value, path, read_field)) {
        return error;
    }
    for (const auto &[present, name] :
         {std::pair{has_priority, "priority"}, std::pair{has_port_begin, "port_begin"},
          std::pair{has_port_end, "port_end"}}) {
        if (!present) {
            return make_error(400, "missing_field", field_path(path, name), "");
        }
    }
    if (rule.port_end < rule.port_begin) {
        return make_error(400, "out_of_range", field_path(path, "port_end"), "below port_begin");
    }
    return std::nullopt;
}

// a patch replaces the whole list
std::optional<ApiError> read_port_rules(JsonVariantConst value, std::string_view path,
                                        std::vector<PortRule> &out) {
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
        if (auto error = read_port_rule(entries[index], field_path(path, std::to_string(index)),
                                        rules[index])) {
            return error;
        }
    }
    out = std::move(rules);
    return std::nullopt;
}

std::optional<ApiError> read_patch(JsonVariantConst root, Config &candidate,
                                   std::optional<std::string_view> &new_passphrase) {
    const auto read_net = [&](std::string_view name, JsonVariantConst value,
                              std::string_view path) -> std::optional<ApiError> {
        if (name == "ip") {
            return read_ipv4(value, path, candidate.net.ip);
        }
        if (name == "mask") {
            return read_ipv4(value, path, candidate.net.mask);
        }
        return unknown_field(path);
    };

    const auto read_link = [&](std::string_view name, JsonVariantConst value,
                               std::string_view path) -> std::optional<ApiError> {
        if (name == "passphrase") {
            std::string_view text;
            if (auto error = read_string(value, path, text)) {
                return error;
            }
            new_passphrase = text;
            return std::nullopt;
        }
        if (name == "passphrase_set") {
            bool flag = false;
            if (auto error = read_bool(value, path, flag)) {
                return error;
            }
            if (flag != candidate.passphrase_set) {
                return make_error(400, "out_of_range", path, "read only");
            }
            return std::nullopt;
        }
        return unknown_field(path);
    };

    const auto read_halow = [&](std::string_view name, JsonVariantConst value,
                                std::string_view path) -> std::optional<ApiError> {
        if (name == "sub_band") {
            return read_sub_band(value, path, candidate.halow.sub_band);
        }
        if (name == "bw_mhz") {
            return read_int(value, path, candidate.halow.bw_mhz);
        }
        if (name == "tx_power_dbm") {
            return read_int(value, path, candidate.halow.tx_power_dbm);
        }
        if (name == "mcs") {
            if (value.isNull()) {
                candidate.halow.mcs = std::nullopt;
                return std::nullopt;
            }
            std::int32_t mcs = 0;
            if (auto error = read_int(value, path, mcs)) {
                return error;
            }
            candidate.halow.mcs = mcs;
            return std::nullopt;
        }
        return unknown_field(path);
    };

    const auto wifi_reader = [](Wifi &wifi) {
        return [&wifi](std::string_view name, JsonVariantConst value,
                       std::string_view path) -> std::optional<ApiError> {
            if (name == "channel") {
                return read_int(value, path, wifi.channel);
            }
            if (name == "bw_mhz") {
                return read_int(value, path, wifi.bw_mhz);
            }
            if (name == "tx_power_dbm") {
                return read_int(value, path, wifi.tx_power_dbm);
            }
            return unknown_field(path);
        };
    };

    const auto read_root = [&](std::string_view name, JsonVariantConst value,
                               std::string_view path) -> std::optional<ApiError> {
        if (name == "role") {
            std::string_view text;
            if (auto error = read_string(value, path, text)) {
                return error;
            }
            if (text == "base") {
                candidate.role = Role::base;
            }
            else if (text == "rover") {
                candidate.role = Role::rover;
            }
            else {
                return make_error(400, "out_of_range", path, "expected \"base\" or \"rover\"");
            }
            return std::nullopt;
        }
        if (name == "net") {
            return read_object(value, path, read_net);
        }
        if (name == "link") {
            return read_object(value, path, read_link);
        }
        if (name == "halow") {
            return read_object(value, path, read_halow);
        }
        if (name == "wifi_2_4") {
            return read_object(value, path, wifi_reader(candidate.wifi_2_4));
        }
        if (name == "wifi_5") {
            return read_object(value, path, wifi_reader(candidate.wifi_5));
        }
        if (name == "port_rules") {
            return read_port_rules(value, path, candidate.port_rules);
        }
        return unknown_field(path);
    };

    return read_object(root, "", read_root);
}

bool contains(std::initializer_list<std::int32_t> values, std::int32_t value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool tx_power_in_range(std::int32_t dbm, std::int32_t max_dbm) {
    return dbm >= TX_POWER_MIN_DBM && dbm <= max_dbm;
}

std::string tx_power_range_reason(std::int32_t max_dbm) {
    return "expected " + std::to_string(TX_POWER_MIN_DBM) + " to " + std::to_string(max_dbm);
}

std::optional<ApiError> validate_net(const Net &net) {
    const std::uint32_t host_bits = ~net.mask;
    const bool contiguous = (host_bits & (host_bits + 1)) == 0;
    const int prefix_length = std::popcount(net.mask);
    if (!contiguous || prefix_length < 8 || prefix_length > 30) {
        return make_error(400, "out_of_range", "net.mask", "expected a contiguous /8 to /30 mask");
    }
    const std::uint32_t first_octet = net.ip >> 24;
    const std::uint32_t host = net.ip & host_bits;
    if (first_octet == 0 || first_octet == 127 || first_octet >= 224 || host == 0 ||
        host == host_bits) {
        return make_error(400, "out_of_range", "net.ip", "not a usable host address for the mask");
    }
    return std::nullopt;
}

std::optional<ApiError> validate_halow(const Halow &halow, const Halow &previous) {
    if (halow.bw_mhz != previous.bw_mhz && !contains({1, 2, 4, 8}, halow.bw_mhz)) {
        return make_error(400, "out_of_range", "halow.bw_mhz", "expected 1, 2, 4 or 8");
    }
    if (halow.tx_power_dbm != previous.tx_power_dbm &&
        !tx_power_in_range(halow.tx_power_dbm, TX_POWER_MAX_DBM)) {
        return make_error(400, "out_of_range", "halow.tx_power_dbm",
                          tx_power_range_reason(TX_POWER_MAX_DBM));
    }
    if (halow.mcs != previous.mcs && halow.mcs && (*halow.mcs < 0 || *halow.mcs > 7)) {
        return make_error(400, "out_of_range", "halow.mcs", "expected 0 to 7 or null");
    }
    return std::nullopt;
}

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

// a retune moves the power limit too, so power is checked whenever either changes
std::optional<ApiError> validate_wifi(std::string_view section, const Wifi &wifi,
                                      const Wifi &previous, bool channel_valid,
                                      std::int32_t max_bw_mhz, std::int32_t max_tx_power_dbm) {
    const bool wifi_retuned = retuned(wifi, previous);
    if (wifi_retuned) {
        if (!channel_valid) {
            return make_error(400, "out_of_range", field_path(section, "channel"),
                              "not a US channel for the band");
        }
        if (!contains({20, 40, 80}, wifi.bw_mhz) || wifi.bw_mhz > max_bw_mhz) {
            return make_error(400, "out_of_range", field_path(section, "bw_mhz"),
                              "width not available on the channel");
        }
    }
    if ((wifi_retuned || wifi.tx_power_dbm != previous.tx_power_dbm) &&
        !tx_power_in_range(wifi.tx_power_dbm, max_tx_power_dbm)) {
        return make_error(400, "out_of_range", field_path(section, "tx_power_dbm"),
                          tx_power_range_reason(max_tx_power_dbm));
    }
    return std::nullopt;
}

bool other_link_up(Link retuned_link) {
    const auto links = {Link::halow, Link::wifi_2_4, Link::wifi_5};
    return std::any_of(links.begin(), links.end(), [retuned_link](Link link) {
        return link != retuned_link && link_status::snapshot(link).up;
    });
}

// parses body and checks every changed field, without the link rules that only apply at runtime
std::optional<ApiError> read_valid_patch(std::string_view body, const Config &previous,
                                         Config &candidate,
                                         std::optional<std::string> &new_passphrase) {
    ArduinoJson::JsonDocument patch;
    const ArduinoJson::DeserializationError parse_error = deserializeJson(patch, body);
    if (parse_error == ArduinoJson::DeserializationError::NoMemory) {
        return make_error(500, "internal", "", "out of memory");
    }
    if (parse_error || !patch.is<JsonObjectConst>()) {
        return make_error(400, "bad_json", "", "body must be one JSON object");
    }

    candidate = previous;
    std::optional<std::string_view> passphrase;
    if (auto error = read_patch(patch.as<JsonVariantConst>(), candidate, passphrase)) {
        return error;
    }

    const bool net_changed =
        candidate.net.ip != previous.net.ip || candidate.net.mask != previous.net.mask;
    if (net_changed) {
        if (auto error = validate_net(candidate.net)) {
            return error;
        }
    }
    if (auto error = validate_halow(candidate.halow, previous.halow)) {
        return error;
    }
    // every 2.4 GHz channel from 1 to 11 has a 40 MHz partner on one side
    const Wifi &wifi_2_4 = candidate.wifi_2_4;
    if (auto error =
            validate_wifi("wifi_2_4", wifi_2_4, previous.wifi_2_4,
                          wifi_2_4.channel >= 1 && wifi_2_4.channel <= 11, 40, TX_POWER_MAX_DBM)) {
        return error;
    }
    const Wifi &wifi_5 = candidate.wifi_5;
    const bool channel_5_valid =
        contains({36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116,
                  120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165},
                 wifi_5.channel);
    const std::int32_t max_tx_power_5_dbm =
        wifi_5.channel <= LAST_UNII_2_CHANNEL ? UNII_1_2_TX_POWER_MAX_DBM : TX_POWER_MAX_DBM;
    // 165 is the only US channel with no 40 or 80 MHz partner
    const std::int32_t max_bw_5_mhz = wifi_5.channel == 165 ? 20 : 80;
    if (auto error = validate_wifi("wifi_5", wifi_5, previous.wifi_5, channel_5_valid, max_bw_5_mhz,
                                   max_tx_power_5_dbm)) {
        return error;
    }
    if (passphrase && *passphrase != current_passphrase) {
        if (passphrase->size() < 8 || passphrase->size() > 63) {
            return make_error(400, "out_of_range", "link.passphrase",
                              "expected 8 to 63 characters");
        }
        new_passphrase = std::string{*passphrase};
    }
    return std::nullopt;
}

void make_current(Config candidate, std::optional<std::string> new_passphrase) {
    const MutexLock lock{current_mutex};
    if (new_passphrase) {
        current_passphrase = std::move(*new_passphrase);
        candidate.passphrase_set = true;
    }
    current_config = candidate;
}

void find_retuned_link(Change &change, const Config &previous) {
    const Config &candidate = change.config;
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

// the API never returns the passphrase, and a patch cannot set the read only passphrase_set
std::string stored_json(const Config &config, std::string_view passphrase) {
    ArduinoJson::JsonDocument document;
    write_json(document.to<ArduinoJson::JsonVariant>(), config);
    document["link"].remove("passphrase_set");
    if (!passphrase.empty()) {
        document["link"]["passphrase"] = passphrase;
    }
    std::string json;
    serializeJson(document, json);
    return json;
}

} // namespace

ApiError make_error(int status, std::string_view code, std::string_view field,
                    std::string_view reason) {
    return ApiError{.status = status,
                    .code = std::string{code},
                    .field = std::string{field},
                    .reason = std::string{reason}};
}

void init() {
    current_mutex = osMutexNew(nullptr);
    if (const auto stored = storage::load()) {
        Change change;
        if (const auto error =
                read_valid_patch(*stored, current_config, change.config, change.new_passphrase)) {
            std::printf("config: saved config rejected at %s, using defaults\n",
                        error->field.c_str());
        }
        else {
            make_current(std::move(change.config), std::move(change.new_passphrase));
        }
    }
    booted_role = current_config.role;
}

Config current() {
    const MutexLock lock{current_mutex};
    return current_config;
}

Role boot_role() { return booted_role; }

std::string passphrase() {
    const MutexLock lock{current_mutex};
    return current_passphrase.empty() ? std::string{DEFAULT_PASSPHRASE} : current_passphrase;
}

std::optional<ApiError> plan_patch(std::string_view body, Change &change) {
    const Config &previous = current_config;
    if (auto error = read_valid_patch(body, previous, change.config, change.new_passphrase)) {
        return error;
    }
    const int retuned_count = int{retuned(change.config.halow, previous.halow)} +
                              int{retuned(change.config.wifi_2_4, previous.wifi_2_4)} +
                              int{retuned(change.config.wifi_5, previous.wifi_5)};
    if (retuned_count > 1) {
        return make_error(400, "multiple_links_changed", "", "retune one link at a time");
    }
    find_retuned_link(change, previous);
    if (change.retuned_link && !other_link_up(*change.retuned_link)) {
        return make_error(409, "other_link_down", change.retuned_field, "no other link is up");
    }
    return std::nullopt;
}

std::optional<ApiError> plan_peer_patch(std::string_view body, Change &change) {
    if (auto error = read_valid_patch(body, current_config, change.config, change.new_passphrase)) {
        return error;
    }
    find_retuned_link(change, current_config);
    return std::nullopt;
}

std::string peer_patch(const Change &change) {
    ArduinoJson::JsonDocument document;
    if (change.new_passphrase) {
        document["link"]["passphrase"] = *change.new_passphrase;
    }
    if (change.retuned_link) {
        write_tuning(document, change.config, *change.retuned_link);
    }
    std::string json;
    serializeJson(document, json);
    return json;
}

std::string shared_patch() {
    Config config;
    std::string set_passphrase;
    {
        const MutexLock lock{current_mutex};
        config = current_config;
        set_passphrase = current_passphrase;
    }
    ArduinoJson::JsonDocument document;
    if (!set_passphrase.empty()) {
        document["link"]["passphrase"] = set_passphrase;
    }
    for (const Link link : {Link::halow, Link::wifi_2_4, Link::wifi_5}) {
        write_tuning(document, config, link);
    }
    std::string json;
    serializeJson(document, json);
    return json;
}

bool commit(Change change) {
    if (!storage::save(stored_json(change.config, change.new_passphrase.value_or(current_passphrase)))) {
        return false;
    }
    make_current(std::move(change.config), std::move(change.new_passphrase));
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

std::string_view role_name(Role role) { return role == Role::base ? "base" : "rover"; }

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

void write_json(ArduinoJson::JsonVariant out, const Config &config) {
    out["role"] = role_name(config.role);
    out["net"]["ip"] = format_ipv4(config.net.ip);
    out["net"]["mask"] = format_ipv4(config.net.mask);
    out["link"]["passphrase_set"] = config.passphrase_set;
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
    const auto rules = out["port_rules"].to<ArduinoJson::JsonArray>();
    for (const PortRule &rule : config.port_rules) {
        const auto entry = rules.add<ArduinoJson::JsonObject>();
        entry["priority"] = priority_name(rule.priority);
        entry["port_begin"] = rule.port_begin;
        entry["port_end"] = rule.port_end;
    }
}

} // namespace mrover::config
