#include "RingBuffer.hpp"

#include "eth_bridge.hpp"

namespace mrover {
    // constant initialized, so neither core's startup code writes them, see eth_bridge.ld
    [[gnu::section(".TxRingBuffer")]] constinit std::array<RingBuffer<TX_RB_CAPACITY>, NUM_PACKET_PRIORITIES> tx_ring_bufs;
    [[gnu::section(".RxRingBuffer")]] constinit std::array<RingBuffer<RX_RB_CAPACITY>, NUM_PACKET_PRIORITIES> rx_ring_bufs;

    // initialize ring buffer
    void RingBufferBase::init(uint32_t hsem_id, PacketPriority priority) {
        m_head.store(0);
        m_tail.store(0);
        m_hsem = hsem_id;
        m_priority = priority;
    }

    // returns true if the buffer is full, false otherwise
    bool RingBufferBase::isFull(std::size_t capacity) const {
        eth_bridge::refresh(&m_tail, sizeof m_tail);
        return m_head.load(std::memory_order_relaxed) - m_tail.load(std::memory_order_acquire) == capacity;
    }

    // returns true if the buffer is empty, false otherwise
    bool RingBufferBase::isEmpty() const {
        eth_bridge::refresh(&m_head, sizeof m_head);
        return m_head.load(std::memory_order_acquire) == m_tail.load(std::memory_order_relaxed);
    }

    BufferSlot* RingBufferBase::reserve(BufferSlot* buf, std::size_t capacity) {
        if (isFull(capacity)) {
            return nullptr;
        }
        return &buf[m_head.load(std::memory_order_relaxed) % capacity];
    }

    void RingBufferBase::commitPush() {
        m_head.store(m_head.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        if (m_hsem != 0) {
            eth_bridge::notify(m_hsem);
        }
    }

    const BufferSlot* RingBufferBase::front(const BufferSlot* buf, std::size_t capacity) const {
        if (isEmpty()) {
            return nullptr;
        }
        const BufferSlot* const slot = &buf[m_tail.load(std::memory_order_relaxed) % capacity];
        eth_bridge::refresh(slot, sizeof *slot);
        return slot;
    }

    void RingBufferBase::commitPop() {
        m_tail.store(m_tail.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    void RingBufferBase::countDrop() const {
        const auto index = static_cast<std::size_t>(m_priority);
        if (m_hsem == eth_bridge::HSEM_TX_RING) {
            eth_bridge::count_drop(eth_bridge::shared.tx_ring_dropped[index]);
        } else if (m_hsem == eth_bridge::HSEM_RX_RING) {
            eth_bridge::count_drop(eth_bridge::shared.rx_ring_dropped[index]);
        }
    }

    bool RingBufferBase::pushBytes(BufferSlot* buf, std::size_t capacity, const uint8_t* packet,
                                   uint16_t len, SlotType slot_type) {
        if (packet == nullptr || len > MTU) {
            countDrop();
            return false;
        }
        BufferSlot* const slot = reserve(buf, capacity);
        if (slot == nullptr) {
            countDrop();
            return false;
        }
        slot->slot_type = slot_type;
        slot->len = len;
        eth_bridge::copy_to_ring(slot->packet.data(), packet, len);
        commitPush();
        return true;
    }
}
