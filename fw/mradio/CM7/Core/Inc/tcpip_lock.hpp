#pragma once

#include "lwip/tcpip.h"

namespace mrover {

// RAII wrapper for locking CM7 core
class TcpipCoreLock {
public:
    TcpipCoreLock() { LOCK_TCPIP_CORE(); }
    ~TcpipCoreLock() { UNLOCK_TCPIP_CORE(); }
    TcpipCoreLock(const TcpipCoreLock &) = delete;
    TcpipCoreLock &operator=(const TcpipCoreLock &) = delete;
};

} // namespace mrover
