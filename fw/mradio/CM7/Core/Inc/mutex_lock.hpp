#pragma once

#include "cmsis_os2.h"

namespace mrover {

// RAII wrapper for mutex
class MutexLock {
public:
    explicit MutexLock(osMutexId_t mutex) : m_mutex{mutex} {
        static_cast<void>(osMutexAcquire(m_mutex, osWaitForever));
    }
    ~MutexLock() { static_cast<void>(osMutexRelease(m_mutex)); }
    MutexLock(const MutexLock &) = delete;
    MutexLock &operator=(const MutexLock &) = delete;

private:
    osMutexId_t m_mutex;
};

} // namespace mrover
