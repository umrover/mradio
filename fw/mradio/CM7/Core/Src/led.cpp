#include "led.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "cmsis_os2.h"
#include "link_status.hpp"
#include "main.h"

namespace mrover::led {
namespace {

constexpr std::uint32_t POLL_MS = 20;
constexpr std::uint32_t ACTIVITY_BLINK_MS = 100;

constexpr osThreadAttr_t TASK_ATTRIBUTES = {
    .name = "led",
    .stack_size = 1024,
    .priority = osPriorityLow,
};

struct Led {
    GPIO_TypeDef *port;
    std::uint32_t pin;
};

const Led SYSTEM_LED = {LED_SYSTEM_GPIO_Port, LED_SYSTEM_Pin};
// indexed by config::Link
const std::array<Led, 3> LINK_LEDS = {{
    {LED_HALOW_GPIO_Port, LED_HALOW_Pin},
    {LED_WIFI_2_4_GPIO_Port, LED_WIFI_2_4_Pin},
    {LED_WIFI_5_GPIO_Port, LED_WIFI_5_Pin},
}};

std::atomic<bool> system_ready{false};
std::array<std::atomic<bool>, 3> link_started{};

void set_led(const Led &led, bool on) {
    if (on) {
        LL_GPIO_SetOutputPin(led.port, led.pin);
    }
    else {
        LL_GPIO_ResetOutputPin(led.port, led.pin);
    }
}

[[noreturn]] void led_task(void * /*argument*/) {
    std::array<std::uint32_t, 3> acked_seen{};
    std::array<std::optional<std::uint32_t>, 3> last_ack_ms{};
    for (;;) {
        const std::uint32_t now = HAL_GetTick();
        set_led(SYSTEM_LED, system_ready);
        for (std::size_t index = 0; index < LINK_LEDS.size(); ++index) {
            const std::uint32_t acked =
                link_status::snapshot(static_cast<config::Link>(index)).heartbeats_acked;
            if (acked != acked_seen[index]) {
                acked_seen[index] = acked;
                last_ack_ms[index] = now;
            }
            const bool blinking =
                last_ack_ms[index].has_value() && now - *last_ack_ms[index] < ACTIVITY_BLINK_MS;
            set_led(LINK_LEDS[index], link_started[index] && !blinking);
        }
        osDelay(POLL_MS);
    }
}

} // namespace

bool start() { return osThreadNew(led_task, nullptr, &TASK_ATTRIBUTES) != nullptr; }

void mark_started(config::Link link) { link_started[static_cast<std::size_t>(link)] = true; }

void mark_system_ready() { system_ready = true; }

} // namespace mrover::led
