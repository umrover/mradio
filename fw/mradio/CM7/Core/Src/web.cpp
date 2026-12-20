#include "web.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "FreeRTOS.h"
#include "PacketInfo.hpp"
#include "config.hpp"
#include "control.hpp"
#include "eth.hpp"
#include "EthBridge.hpp"
#include "RingBuffer.hpp"
#include "link_status.hpp"
#include "lwip/apps/fs.h"
#include "lwip/apps/httpd.h"
#include "lwip/def.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/timeouts.h"
#include "mcu_stats.hpp"
#include "mradio.hpp"
#include "portable.h"
#include "stm32h7xx_hal.h"
#include "tcpip_lock.hpp"
#include "uptime.hpp"

extern "C" {
extern const char _binary_index_html_start[];
extern const char _binary_index_html_end[];
}

namespace mrover::web {
namespace {

constexpr std::size_t MAX_POST_BODY_BYTES = 1024;
constexpr std::size_t MAX_POSTS_IN_FLIGHT = 2;
constexpr std::string_view POST_RESPONSE_URI = "/api/.post";
// long enough for the reboot response to leave the TCP send buffer first
constexpr std::uint32_t REBOOT_DELAY_MS = 500;

using ArduinoJson::JsonDocument;
using ArduinoJson::JsonObject;

// httpd answers a POST only once every body byte is acknowledged, so holding them back defers it
struct PostSlot {
    void *connection = nullptr;
    std::uint32_t tag = 0;
    bool reboot = false;
    std::size_t content_length = 0;
    std::size_t unacknowledged_bytes = 0;
    std::string body;
    std::unique_ptr<char[]> response;
};

std::vector<PostSlot> post_slots;
std::uint32_t next_post_tag = 1;
// httpd opens the response file inside the same httpd_post_finished call, so one slot suffices
std::unique_ptr<char[]> pending_post_response;
std::string_view reset_reason = "unknown";

constexpr uint32_t LOAD_SAMPLE_MS = 1000;
// sampled on a timer so every client sees the same window, null until the first one ends
mcu_stats::CpuSample last_cpu_sample{};
std::optional<uint32_t> cm7_load_pct;

void sample_load(void * /*arg*/) {
    cm7_load_pct = mcu_stats::get_cpu_util_pct_since(last_cpu_sample);
    sys_timeout(LOAD_SAMPLE_MS, sample_load, nullptr);
}

std::string_view index_html() {
    const auto start = reinterpret_cast<std::uintptr_t>(_binary_index_html_start);
    const auto end = reinterpret_cast<std::uintptr_t>(_binary_index_html_end);
    return {_binary_index_html_start, end - start};
}

std::string_view reason_phrase(int status) {
    switch (status) {
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 404:
        return "Not Found";
    case 409:
        return "Conflict";
    case 413:
        return "Content Too Large";
    case 415:
        return "Unsupported Media Type";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    default:
        return "Internal Server Error";
    }
}

void write_error(JsonDocument &json, const config::ApiError &error) {
    json["error"] = error.code;
    if (error.field.empty()) {
        json["field"] = nullptr;
    }
    else {
        json["field"] = error.field;
    }
    json["reason"] = error.reason;
}

template <typename BodyWriter>
std::unique_ptr<char[]> make_response(int status, BodyWriter &&write_body) {
    JsonDocument json;
    write_body(json);
    if (json.overflowed()) {
        status = 500;
        json.clear();
        write_error(json, config::make_error(500, "internal", "", "out of memory"));
    }
    const std::size_t body_size = measureJson(json);

    const auto write_header = [&](char *out, std::size_t size) {
        return std::snprintf(
            out, size,
            "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\nContent-Length: %u\r\n"
            "Cache-Control: no-store\r\n\r\n",
            status, reason_phrase(status).data(), static_cast<unsigned>(body_size));
    };
    const auto header_size = static_cast<std::size_t>(write_header(nullptr, 0));
    auto bytes = std::make_unique_for_overwrite<char[]>(header_size + body_size + 1);
    write_header(bytes.get(), header_size + 1);
    serializeJson(json, bytes.get() + header_size, body_size + 1);
    return bytes;
}

std::unique_ptr<char[]> error_response(const config::ApiError &error) {
    return make_response(error.status, [&error](JsonDocument &json) { write_error(json, error); });
}

template <typename Value> void write_optional(JsonObject json, const char *key, const std::optional<Value> &value) {
    if (value) {
        json[key] = *value;
    }
    else {
        json[key] = nullptr;
    }
}

void write_link_state(JsonObject link_json, const link_status::Status &link, std::uint32_t now_ms) {
    link_json["state"] = config::enum_to_name(link.state);
    link_json["state_s"] = (now_ms - link.changed_ms) / 1000;
}

void write_heartbeats(JsonObject link_json, const link_status::Status &link) {
    write_optional(link_json, "rtt_ms", link.rtt_ms);
    link_json["heartbeats_sent"] = link.heartbeats_sent;
    link_json["heartbeats_acked"] = link.heartbeats_acked;
}

void write_local_link(JsonObject link_json, const link_status::Status &link) {
    write_optional(link_json, "rssi_dbm", link.rssi_dbm);
    write_optional(link_json, "noise_dbm", link.noise_dbm);
    std::optional<std::int32_t> snr_db;
    if (link.rssi_dbm && link.noise_dbm) {
        snr_db = *link.rssi_dbm - *link.noise_dbm;
    }
    write_optional(link_json, "snr_db", snr_db);
    write_optional(link_json, "mcs", link.tx.mcs);
    link_json["tx_bytes"] = link.tx_bytes;
    link_json["rx_bytes"] = link.rx_bytes;
    write_optional(link_json, "tx_packets", link.tx.packets);
    write_optional(link_json, "tx_failed", link.tx.failed);
    std::optional<double> tx_pkt_loss_pct;
    if (link.tx.packets && link.tx.failed && *link.tx.packets > 0) {
        const std::uint64_t failed = std::min(*link.tx.failed, *link.tx.packets);
        const std::uint64_t hundredths = (failed * 10000 + *link.tx.packets / 2) / *link.tx.packets;
        tx_pkt_loss_pct = static_cast<double>(hundredths) / 100.0;
    }
    write_optional(link_json, "tx_pkt_loss_pct", tx_pkt_loss_pct);
    write_optional(link_json, "tx_status_gap_max_ms", link.tx.status_gap_max_ms);
    write_optional(link_json, "tx_status_stalls", link.tx.status_stalls);
}

void write_status(JsonDocument &json) {
    const config::Config running = running_config();
    const std::uint32_t now_ms = HAL_GetTick();
    const link_status::Status halow_link = link_status::get_snapshot(Link::halow);

    const JsonObject halow = json["links"]["halow"].to<JsonObject>();
    write_link_state(halow, halow_link, now_ms);
    halow["sub_band"] = config::enum_to_name(running.halow.sub_band);
    halow["bw_mhz"] = running.halow.bw_mhz;
    write_heartbeats(halow, halow_link);

    const auto wifi_links = {std::tuple{"wifi_2_4", Link::wifi_2_4, running.wifi_2_4},
                             std::tuple{"wifi_5", Link::wifi_5, running.wifi_5}};
    for (const auto &[name, link, settings] : wifi_links) {
        const link_status::Status wifi_link = link_status::get_snapshot(link);
        const JsonObject wifi = json["links"][name].to<JsonObject>();
        write_link_state(wifi, wifi_link, now_ms);
        wifi["channel"] = settings.channel;
        wifi["bw_mhz"] = settings.bw_mhz;
        write_heartbeats(wifi, wifi_link);
    }

    const JsonObject local = json["local"].to<JsonObject>();
    local["role"] = config::enum_to_name(config::boot_role());
    local["ip"] =
        config::format_ipv4(lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&eth::interface()))));
    local["uptime_ms"] = uptime::ms();
    local["fw"] = MRADIO_FW_VERSION;
    write_local_link(local["links"]["halow"].to<JsonObject>(), halow_link);
    write_local_link(local["links"]["wifi_2_4"].to<JsonObject>(),
                     link_status::get_snapshot(Link::wifi_2_4));
    write_local_link(local["links"]["wifi_5"].to<JsonObject>(),
                     link_status::get_snapshot(Link::wifi_5));

    const JsonObject system = local["system"].to<JsonObject>();
    write_optional(system, "mcu_temp_c", mcu_stats::temp_c());
    // the mmosal alloc shim routes malloc and new to this heap too
    system["heap_free"] = xPortGetFreeHeapSize();
    system["heap_min"] = xPortGetMinimumEverFreeHeapSize();
    write_optional(system, "cm7_load_pct", cm7_load_pct);
    system["cm4_load_pct"] = read_from_cm4(shared.cm4_load_pct);
    system["eth"] = eth::link_state();
    system["reset_reason"] = reset_reason;

    const auto write_ring_metrics = [&](const char *key, auto &&read_metric) {
        const JsonObject metrics = system[key].to<JsonObject>();
        for (const auto &[name, priority] :
             {std::pair{"low", PacketPriority::LOW}, std::pair{"medium", PacketPriority::MEDIUM},
              std::pair{"high", PacketPriority::HIGH}}) {
            metrics[name] = read_metric(priority);
        }
    };
    write_ring_metrics("tx_ring_size",
                       [](PacketPriority priority) { return tx_ring(priority).size(); });
    write_ring_metrics("rx_ring_size",
                       [](PacketPriority priority) { return rx_ring(priority).size(); });
    write_ring_metrics("tx_ring_dropped", [](PacketPriority priority) {
        return read_from_cm4(shared.tx_ring_dropped[static_cast<std::size_t>(priority)]);
    });
    write_ring_metrics("rx_ring_dropped", [](PacketPriority priority) {
        return shared.rx_ring_dropped[static_cast<std::size_t>(priority)].load(
            std::memory_order_relaxed);
    });
}

// every system reset also drives NRST and sets PINRST, and a power on also sets BORRST
std::string_view decode_reset_reason() {
    const auto flagged = [](std::initializer_list<std::uint32_t> flags) {
        return std::any_of(flags.begin(), flags.end(),
                           [](std::uint32_t flag) { return __HAL_RCC_C1_GET_FLAG(flag) != 0U; });
    };
    if (flagged({RCC_FLAG_PORRST})) {
        return "power_on";
    }
    if (flagged({RCC_FLAG_BORRST})) {
        return "brownout";
    }
    if (flagged({RCC_FLAG_IWDG1RST, RCC_FLAG_IWDG2RST, RCC_FLAG_WWDG1RST, RCC_FLAG_WWDG2RST})) {
        return "watchdog";
    }
    if (flagged({RCC_FLAG_SFTR1ST, RCC_FLAG_SFTR2ST})) {
        return "software";
    }
    if (flagged({RCC_FLAG_PINRST})) {
        return "pin";
    }
    return "unknown";
}

void capture_reset_reason() {
    reset_reason = decode_reset_reason();
    __HAL_RCC_C1_CLEAR_RESET_FLAGS();
}

void reboot_now(void * /*arg*/) { NVIC_SystemReset(); }

std::unique_ptr<char[]> config_response() {
    return make_response(200, [](JsonDocument &json) {
        config::write_json(json.to<ArduinoJson::JsonVariant>(), config::current());
    });
}

// call with the core lock held
void respond(std::vector<PostSlot>::iterator slot, std::unique_ptr<char[]> response) {
    slot->response = std::move(response);
    void *const connection = slot->connection;
    const auto acknowledged = static_cast<u16_t>(slot->unacknowledged_bytes);
    slot->unacknowledged_bytes = 0;
    // httpd_post_finished erases the slot from inside this call
    httpd_post_data_recved(connection, acknowledged);
}

void on_patch_done(std::uint32_t tag, std::optional<config::ApiError> error) {
    const auto slot = std::ranges::find(post_slots, tag, &PostSlot::tag);
    if (slot == post_slots.end()) {
        return;
    }
    respond(slot, error ? error_response(*error) : config_response());
}

void start_post(std::vector<PostSlot>::iterator slot) {
    if (slot->reboot) {
        sys_timeout(REBOOT_DELAY_MS, reboot_now, nullptr);
        respond(slot, make_response(200, [](JsonDocument &json) { json["ok"] = true; }));
        return;
    }
    if (!control::submit_patch(slot->body, slot->tag, on_patch_done)) {
        respond(slot, error_response(config::make_error(503, "busy", "", "a change is in progress")));
    }
}

void set_response_uri(char *response_uri, u16_t response_uri_len) {
    std::snprintf(response_uri, response_uri_len, "%.*s",
                  static_cast<int>(POST_RESPONSE_URI.size()), POST_RESPONSE_URI.data());
}

err_t reject_post(const config::ApiError &error, char *response_uri, u16_t response_uri_len) {
    pending_post_response = error_response(error);
    set_response_uri(response_uri, response_uri_len);
    return ERR_ARG;
}

int open_response(fs_file *file, std::unique_ptr<char[]> response) {
    if (!response) {
        return 0;
    }
    file->len = static_cast<int>(std::strlen(response.get()));
    file->index = file->len;
    file->flags = FS_FILE_FLAGS_HEADER_INCLUDED;
    file->data = response.release();
    return 1;
}

} // namespace

bool init() {
    capture_reset_reason();

    const config::Net net = config::current().net;
    ip4_addr_t ip;
    ip4_addr_t mask;
    ip4_addr_set_u32(&ip, lwip_htonl(net.ip));
    ip4_addr_set_u32(&mask, lwip_htonl(net.mask));
    if (!eth::init(ip, mask)) {
        return false;
    }

    {
        const TcpipCoreLock lock;
        httpd_init();
        sample_load(nullptr);
    }
    std::printf("web: serving on http://%s\n", config::format_ipv4(net.ip).c_str());
    return true;
}

} // namespace mrover::web

// lwIP httpd hooks

int fs_open_custom(struct fs_file *file, const char *name) {
    using namespace mrover::web;
    const std::string_view path{name};

    if (path == "/index.html") {
        const std::string_view page = index_html();
        file->data = page.data();
        file->len = static_cast<int>(page.size());
        file->index = file->len;
        file->flags = FS_FILE_FLAGS_HEADER_INCLUDED;
        return 1;
    }
    if (path == "/api/config") {
        return open_response(file, make_response(200, [](JsonDocument &json) {
                                 mrover::config::write_json(json.to<ArduinoJson::JsonVariant>(),
                                                            mrover::config::current());
                             }));
    }
    if (path == "/api/status") {
        return open_response(file, make_response(200, write_status));
    }
    if (path == POST_RESPONSE_URI) {
        return open_response(file, std::move(pending_post_response));
    }
    if (path == "/404.html") {
        return open_response(
            file, error_response(mrover::config::make_error(404, "not_found", "", "no such path")));
    }
    return 0;
}

void fs_close_custom(struct fs_file *file) {
    if (file->data != mrover::web::index_html().data()) {
        const std::unique_ptr<char[]> owned{const_cast<char *>(file->data)};
    }
}

err_t httpd_post_begin(void *connection, const char *uri, const char *http_request,
                       u16_t http_request_len, int content_len, char *response_uri,
                       u16_t response_uri_len, u8_t *post_auto_wnd) {
    using namespace mrover::web;
    const std::string_view path{uri};
    const bool reboot = path == "/api/reboot";
    if (!reboot && path != "/api/config") {
        return reject_post(mrover::config::make_error(404, "not_found", "", "no such path"),
                           response_uri, response_uri_len);
    }
    // a cross-site form can only send text/plain or form types, and a JSON fetch from another
    // origin needs a preflight, which httpd answers with 501
    if (lwip_strnistr(http_request, "content-type: application/json", http_request_len) ==
        nullptr) {
        return reject_post(mrover::config::make_error(415, "unsupported_media_type", "",
                                                      "expected Content-Type: application/json"),
                           response_uri, response_uri_len);
    }
    if (content_len < 0 || static_cast<std::size_t>(content_len) > MAX_POST_BODY_BYTES) {
        return reject_post(mrover::config::make_error(413, "too_large", "",
                                                      "body larger than " +
                                                          std::to_string(MAX_POST_BODY_BYTES) +
                                                          " bytes"),
                           response_uri, response_uri_len);
    }
    if (post_slots.size() >= MAX_POSTS_IN_FLIGHT) {
        return reject_post(
            mrover::config::make_error(503, "busy", "", "too many requests in flight"),
            response_uri, response_uri_len);
    }
    post_slots.push_back(PostSlot{.connection = connection,
                                  .tag = next_post_tag++,
                                  .reboot = reboot,
                                  .content_length = static_cast<std::size_t>(content_len),
                                  .unacknowledged_bytes = 0,
                                  .body = {},
                                  .response = nullptr});
    *post_auto_wnd = 0;
    return ERR_OK;
}

err_t httpd_post_receive_data(void *connection, struct pbuf *p) {
    if (p == nullptr) {
        return ERR_OK;
    }
    using namespace mrover::web;
    const auto slot = std::ranges::find(post_slots, connection, &PostSlot::connection);
    if (slot == post_slots.end()) {
        pbuf_free(p);
        return ERR_VAL;
    }
    slot->unacknowledged_bytes += p->tot_len;
    const std::size_t received = slot->body.size();
    const std::size_t count = std::min<std::size_t>(p->tot_len, slot->content_length - received);
    slot->body.resize(received + count);
    pbuf_copy_partial(p, slot->body.data() + received, static_cast<u16_t>(count), 0);
    pbuf_free(p);
    if (slot->body.size() == slot->content_length) {
        start_post(slot);
    }
    return ERR_OK;
}

void httpd_post_finished(void *connection, char *response_uri, u16_t response_uri_len) {
    using namespace mrover::web;
    const auto slot = std::ranges::find(post_slots, connection, &PostSlot::connection);
    if (slot == post_slots.end()) {
        return;
    }
    PostSlot finished = std::move(*slot);
    post_slots.erase(slot);
    // httpd also calls this when the client disconnects first, and then nobody reads a response
    if (finished.response) {
        pending_post_response = std::move(finished.response);
        set_response_uri(response_uri, response_uri_len);
    }
}
