#include "RingBuffer.hpp"

namespace mrover {
    // constant initialized, so neither core's startup code writes them, see sram4.ld
    [[gnu::section(".TxRingBuffer")]] constinit RingBuffer tx_ring_buf;
    [[gnu::section(".RxRingBuffer")]] constinit RingBuffer rx_ring_buf;

    // initialize ring buffer
    void RingBuffer::init() {
        m_head.store(0);
        m_tail.store(0);
    }

    // returns true if the buffer is full, false otherwise
    bool RingBuffer::isFull() const {
        return m_head.load(std::memory_order_relaxed) - m_tail.load(std::memory_order_acquire) == RB_CAPACITY;
    }

    // returns true if the buffer is empty, false otherwise
    bool RingBuffer::isEmpty() const {
        return m_head.load(std::memory_order_acquire) == m_tail.load(std::memory_order_relaxed);
    }

    BufferSlot* RingBuffer::reserve() {
        if (isFull()) {
            return nullptr;
        }
        return &m_buf[m_head.load(std::memory_order_relaxed) % RB_CAPACITY];
    }

    void RingBuffer::push() {
        m_head.store(m_head.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    const BufferSlot* RingBuffer::front() const {
        if (isEmpty()) {
            return nullptr;
        }
        return &m_buf[m_tail.load(std::memory_order_relaxed) % RB_CAPACITY];
    }

    void RingBuffer::pop() {
        m_tail.store(m_tail.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
}
