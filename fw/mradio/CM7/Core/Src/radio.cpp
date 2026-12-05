#include "radio.hpp"

namespace mrover {

bool Radio::is_peer_up() const { return m_peer_up; }

Radio::Signal Radio::signal() const {
    if (!is_peer_up()) {
        return {};
    }
    return read_signal();
}

bool Radio::begin_init(Role role) {
    if (m_state != State::off) {
        return false;
    }
    m_state = State::failed;
    m_role = role;
    return true;
}

void Radio::finish_init() { m_state = State::on; }

bool Radio::is_on() const { return m_state == State::on; }

bool Radio::is_ap() const { return m_role == Role::ap; } // TODO: Redundant? Shouldn't like both be aps on whichever radio is ap?

void Radio::set_peer_up(bool up) { m_peer_up = up; }

} // namespace mrover
