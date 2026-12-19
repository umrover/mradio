#include "RingBuffer.hpp"

#include <algorithm>

#include "EthBridge.hpp"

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
        refresh(&m_tail, sizeof m_tail);
        return m_head.load(std::memory_order_relaxed) - m_tail.load(std::memory_order_acquire) == capacity;
    }

    // returns true if the buffer is empty, false otherwise
    bool RingBufferBase::isEmpty() const {
        refresh(&m_head, sizeof m_head);
        return m_head.load(std::memory_order_acquire) == m_tail.load(std::memory_order_relaxed);
    }

    // returns the number of queued slots in the ring buffer
    std::size_t RingBufferBase::size(std::size_t capacity) const {
        std::uint32_t head = 0;
        std::uint32_t tail = 0;
        if (m_hsem == HSEM_TX_RING) {
            tail = m_tail.load(std::memory_order_acquire);
            refresh(&m_head, sizeof m_head);
            head = m_head.load(std::memory_order_acquire);
        } else {
            head = m_head.load(std::memory_order_acquire);
            refresh(&m_tail, sizeof m_tail);
            tail = m_tail.load(std::memory_order_acquire);
        }
        return std::min<std::size_t>(head - tail, capacity);
    }

    // claims the next available slot in a ring buffer
    BufferSlot* RingBufferBase::reserve(BufferSlot* buf, std::size_t capacity) {
        if (isFull(capacity)) {
            return nullptr;
        }
        return &buf[m_head.load(std::memory_order_relaxed) % capacity];
    }

    // publishes a newly filled slot to consumer core
    void RingBufferBase::commitPush() {
        m_head.store(m_head.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        if (m_hsem != 0) {
            notify(m_hsem);
        }
    }

    // gets the slot at a ring index after dropping CM7's cached copy of it
    const BufferSlot& RingBufferBase::slotAt(const BufferSlot* buf, std::size_t capacity, std::uint32_t index) {
        const BufferSlot& slot = buf[index % capacity];
        refresh(&slot, sizeof slot);
        return slot;
    }

    // gets the next available slot
    const BufferSlot* RingBufferBase::front(const BufferSlot* buf, std::size_t capacity) const {
        if (isEmpty()) {
            return nullptr;
        }
        return &slotAt(buf, capacity, m_tail.load(std::memory_order_relaxed));
    }

    // commits a pop to producer core
    void RingBufferBase::commitPop() {
        m_tail.store(m_tail.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    // frees the leading slots marked in finished, which has one bit per slot
    void RingBufferBase::releaseFinished(std::uint32_t& finished, std::size_t capacity) {
        while (!isEmpty()) {
            const std::uint32_t slot_bit = 1U << (m_tail.load(std::memory_order_relaxed) % capacity);
            if ((finished & slot_bit) == 0) {
                return;
            }
            finished &= ~slot_bit;
            commitPop();
        }
    }

    // counts a drop for the ring buffer
    void RingBufferBase::countDrop() const {
        const auto index = static_cast<std::size_t>(m_priority);
        if (m_hsem == HSEM_TX_RING) {
            count_drop(shared.tx_ring_dropped[index]);
        } else if (m_hsem == HSEM_RX_RING) {
            count_drop(shared.rx_ring_dropped[index]);
        }
    }

    // pushes buffer into the ring buffer
    bool RingBufferBase::pushBytes(BufferSlot* buf, std::size_t capacity, const uint8_t* packet, uint16_t len, SlotType slot_type, TunnelLink link) {
        if (packet == nullptr || len > MAX_FRAME_BYTES) {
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
        slot->link = link;
        copy_to_ring(slot->packet.data(), packet, len);
        commitPush();
        return true;
    }
}
