#include "radio.hpp"

namespace mrover {

bool Radio::is_peer_up() const { return m_peer_up; }

std::optional<int32_t> Radio::rssi_dbm() const {
    if (is_ap() || !is_peer_up()) {
        return std::nullopt;
    }
    return read_rssi();
}

bool Radio::begin_start(Role role) {
    if (m_state != State::off) {
        return false;
    }
    m_state = State::failed;
    m_role = role;
    return true;
}

void Radio::finish_start() { m_state = State::on; }

bool Radio::is_on() const { return m_state == State::on; }

bool Radio::is_ap() const { return m_role == Role::ap; }

void Radio::set_peer_up(bool up) { m_peer_up = up; }

} // namespace mrover
