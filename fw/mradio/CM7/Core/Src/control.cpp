#include "control.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <utility>

#include "ArduinoJson.hpp"
#include "cmsis_os2.h"
#include "eth.hpp"
#include "link_status.hpp"
#include "lwip/ip.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "mradio.hpp"
#include "tcpip_lock.hpp"

namespace mrover::control {
namespace {

constexpr uint16_t CONTROL_PORT = 5002;
// the peer acks after its flash save, which takes about a second
constexpr uint32_t PEER_RETRY_MS = 600;
constexpr uint32_t PEER_ATTEMPTS = 5;
constexpr uint32_t SHARED_PUSH_MS = 10000;
constexpr uint32_t QUEUE_LENGTH = 4;
constexpr std::size_t MAX_MESSAGE_BYTES = 1024;

constexpr osThreadAttr_t TASK_ATTRIBUTES = {
    .name = "control",
    .stack_size = 1024 * 6,
    .priority = osPriorityBelowNormal,
};

struct Job {
    bool from_peer = false;
    std::string body;
    std::uint32_t tag = 0;
    PatchDone done = nullptr;
    std::uint32_t peer_request_id = 0;
    std::uint32_t api_jobs_seen = 0;
    ip_addr_t peer_address{};
    u16_t peer_port = 0;
};

osMessageQueueId_t jobs = nullptr;
osSemaphoreId_t ack_ready = nullptr;
udp_pcb *pcb = nullptr;
std::atomic<std::uint32_t> awaited_ack{0};
// written by the tcpip thread before it releases ack_ready
std::optional<std::string> ack_rejection;
std::uint32_t next_request_id = 1;
std::atomic<std::uint32_t> api_jobs_done{0};

bool enqueue(std::unique_ptr<Job> job) {
    Job *raw = job.get();
    if (jobs == nullptr || osMessageQueuePut(jobs, &raw, 0, 0) != osOK) {
        return false;
    }
    static_cast<void>(job.release());
    return true;
}

bool send_message(const ArduinoJson::JsonDocument &message, const ip_addr_t &address,
                  u16_t port) {
    std::string text;
    serializeJson(message, text);
    const TcpipCoreLock lock;
    pbuf *const packet = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(text.size()), PBUF_RAM);
    if (packet == nullptr) {
        return false;
    }
    static_cast<void>(pbuf_take(packet, text.data(), static_cast<u16_t>(text.size())));
    const err_t result = udp_sendto(pcb, packet, &address, port);
    pbuf_free(packet);
    return result == ERR_OK;
}

void on_ack(const ArduinoJson::JsonDocument &message) {
    std::uint32_t expected = message["ack"].as<std::uint32_t>();
    if (expected == 0 || !awaited_ack.compare_exchange_strong(expected, 0)) {
        return;
    }
    ack_rejection.reset();
    if (message["error"].is<std::string_view>()) {
        ack_rejection = std::string{message["reason"].as<std::string_view>()};
    }
    osSemaphoreRelease(ack_ready);
}

// runs on the tcpip thread
void on_message(void * /*arg*/, udp_pcb * /*pcb*/, pbuf *packet, const ip_addr_t *address,
                u16_t port) {
    // only the peer radio may sync, so the Ethernet side cannot
    const bool from_radio = ip_current_input_netif() != &eth::interface();
    if (!from_radio || packet->tot_len > MAX_MESSAGE_BYTES) {
        pbuf_free(packet);
        return;
    }
    std::string text(packet->tot_len, '\0');
    pbuf_copy_partial(packet, text.data(), packet->tot_len, 0);
    pbuf_free(packet);
    ArduinoJson::JsonDocument message;
    if (deserializeJson(message, text)) {
        return;
    }
    if (message["ack"].is<std::uint32_t>()) {
        on_ack(message);
        return;
    }
    if (!message["id"].is<std::uint32_t>() || !message["patch"].is<std::string_view>()) {
        return;
    }
    auto job = std::make_unique<Job>();
    job->from_peer = true;
    job->body = std::string{message["patch"].as<std::string_view>()};
    job->peer_request_id = message["id"].as<std::uint32_t>();
    ip_addr_copy(job->peer_address, *address);
    job->peer_port = port;
    job->api_jobs_seen = api_jobs_done;
    // the peer sends again if its request is dropped here
    static_cast<void>(enqueue(std::move(job)));
}

// false when no link is up, a failed send is left to the retries
bool send_to_peer(const ArduinoJson::JsonDocument &message) {
    bool any_link_up = false;
    for (const Link link : {Link::halow, Link::wifi_2_4, Link::wifi_5}) {
        ip_addr_t address{};
        const std::string peer{peer_ip(link)};
        if (link_status::snapshot(link).up && ipaddr_aton(peer.c_str(), &address) != 0) {
            any_link_up = true;
            static_cast<void>(send_message(message, address, CONTROL_PORT));
        }
    }
    return any_link_up;
}

std::uint32_t make_request(ArduinoJson::JsonDocument &request, std::string patch) {
    const std::uint32_t id = next_request_id++;
    request["id"] = id;
    request["patch"] = std::move(patch);
    return id;
}

std::optional<config::ApiError> sync_peer(const config::Change &change) {
    std::string field = "tunnel_link";
    if (change.retuned_link) {
        field = change.retuned_field;
    }
    else if (change.wifi_band_changed) {
        field = "wifi_band";
    }
    ArduinoJson::JsonDocument request;
    const std::uint32_t id = make_request(request, config::peer_patch(change));

    static_cast<void>(osSemaphoreAcquire(ack_ready, 0));
    awaited_ack = id;
    for (uint32_t attempt = 0; attempt < PEER_ATTEMPTS; ++attempt) {
        if (!send_to_peer(request)) {
            break;
        }
        if (osSemaphoreAcquire(ack_ready, PEER_RETRY_MS) == osOK) {
            if (ack_rejection) {
                return config::make_error(502, "peer_unreachable", field,
                                          "peer rejected the change: " + *ack_rejection).error();
            }
            return std::nullopt;
        }
    }
    if (awaited_ack.exchange(0) == 0 && osSemaphoreAcquire(ack_ready, 0) == osOK &&
        !ack_rejection) {
        return std::nullopt;
    }
    return config::make_error(502, "peer_unreachable", field, "no reply from the peer").error();
}

std::optional<config::ApiError> save(config::Change change) {
    if (!config::commit(std::move(change))) {
        return config::make_error(500, "internal", "", "config not saved to flash").error();
    }
    return std::nullopt;
}

void run_api_patch(Job &job) {
    const config::Config before = config::current();
    config::Change change;
    std::optional<config::ApiError> error = config::plan_patch(job.body, change);
    if (!error && change.shared()) {
        error = sync_peer(change);
    }
    if (!error) {
        error = save(std::move(change));
    }
    {
        const TcpipCoreLock lock;
        job.done(job.tag, error);
    }
    if (!error) {
        apply_config(before, config::current());
    }
}

void run_peer_patch(Job &job) {
    const config::Config before = config::current();
    config::Change change;
    std::optional<config::ApiError> error = config::plan_peer_patch(job.body, change);
    // a resent request finds the change already applied
    const bool changed = change.shared();
    if (!error && changed) {
        error = save(std::move(change));
    }
    ArduinoJson::JsonDocument ack;
    ack["ack"] = job.peer_request_id;
    if (error) {
        ack["error"] = error->code;
        ack["reason"] = error->reason;
    }
    if (!send_message(ack, job.peer_address, job.peer_port)) {
        std::printf("control: ack send failed\n");
    }
    if (!error && changed) {
        std::printf("control: applied a change from the peer\n");
        apply_config(before, config::current());
    }
}

void push_shared() {
    ArduinoJson::JsonDocument push;
    static_cast<void>(make_request(push, config::shared_patch()));
    static_cast<void>(send_to_peer(push));
}

void control_task(void *) {
    std::uint32_t last_push_ms = osKernelGetTickCount();
    for (;;) {
        Job *raw = nullptr;
        if (osMessageQueueGet(jobs, &raw, nullptr, SHARED_PUSH_MS) == osOK) {
            const std::unique_ptr<Job> job{raw};
            if (!job->from_peer) {
                run_api_patch(*job);
                ++api_jobs_done;
            }
            // its sender may have given up during the local change, a live request is resent
            else if (job->api_jobs_seen == api_jobs_done) {
                run_peer_patch(*job);
            }
        }
        if (config::boot_role() == config::Role::base &&
            osKernelGetTickCount() - last_push_ms >= SHARED_PUSH_MS) {
            push_shared();
            last_push_ms = osKernelGetTickCount();
        }
    }
}

} // namespace

bool init() {
    jobs = osMessageQueueNew(QUEUE_LENGTH, sizeof(Job *), nullptr);
    ack_ready = osSemaphoreNew(1, 0, nullptr);
    if (jobs == nullptr || ack_ready == nullptr) {
        return false;
    }
    {
        const TcpipCoreLock lock;
        pcb = udp_new();
        if (pcb == nullptr || udp_bind(pcb, IP_ANY_TYPE, CONTROL_PORT) != ERR_OK) {
            return false;
        }
        udp_recv(pcb, on_message, nullptr);
    }
    return osThreadNew(control_task, nullptr, &TASK_ATTRIBUTES) != nullptr;
}

bool submit_patch(std::string body, std::uint32_t tag, PatchDone done) {
    auto job = std::make_unique<Job>();
    job->body = std::move(body);
    job->tag = tag;
    job->done = done;
    return enqueue(std::move(job));
}

} // namespace mrover::control
