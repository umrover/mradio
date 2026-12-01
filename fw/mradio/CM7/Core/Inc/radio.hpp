#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string_view>

namespace mrover {

class Radio {
public:
    enum class Role : uint8_t { ap, sta };

    struct BaseConfig {
        Role role = Role::sta;
        std::string_view ssid;
        std::string_view passphrase;
        std::string_view local_ip;
        std::string_view netmask = "255.255.255.0";
        std::string_view gateway;
    };

    Radio(const Radio &) = delete;
    Radio &operator=(const Radio &) = delete;

    bool is_on() const;
    bool is_peer_up() const;
    // station only
    std::optional<int32_t> rssi_dbm() const;

protected:
    Radio() = default;
    ~Radio() = default;

    [[nodiscard]] bool begin_init(Role role);
    void finish_init();
    bool is_ap() const;
    void set_peer_up(bool up);

private:
    virtual std::optional<int32_t> read_rssi() const = 0;

    enum class State : uint8_t { off, failed, on };

    State m_state = State::off;
    Role m_role = Role::sta;
    std::atomic<bool> m_peer_up{false};
};

} // namespace mrover
