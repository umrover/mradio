#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "PacketInfo.hpp"
#include "TunnelLinks.hpp"

#define TX_RB_CAPACITY 16 // capacity of each tx ring buffer
#define RX_RB_CAPACITY 16 // capacity of each rx ring buffer

namespace mrover {
    // struct for each slot in ring buffer
    struct alignas(32) BufferSlot {
        std::array<uint8_t, MAX_FRAME_BYTES> packet{}; // raw packet
        uint16_t len = 0; // length of the packet
        SlotType slot_type = SlotType::SINGLE_FRAME; // single frame or grouped frames
        TunnelLink link = TunnelLink::halow; // link to send over, only set in tx rings
    };

    // shared memory ring buffer implementation
    class RingBufferBase {
    protected:
        std::atomic<uint32_t> m_head{0}; // head index
        std::atomic<uint32_t> m_tail{0}; // tail index
        uint32_t m_hsem{0}; // hardware semaphore notified on push
        PacketPriority m_priority{PacketPriority::LOW}; // priority ring index for drop stats

        // returns true if the buffer is full, false otherwise
        bool isFull(std::size_t capacity) const;

        // claims the next available slot in a ring buffer
        BufferSlot* reserve(BufferSlot* buf, std::size_t capacity);

        // publishes a newly filled slot to consumer core
        void commitPush();

        // gets the slot at a ring index after dropping CM7's cached copy of it
        static const BufferSlot& slotAt(const BufferSlot* buf, std::size_t capacity, std::uint32_t index);

        // gets the next available slot
        const BufferSlot* front(const BufferSlot* buf, std::size_t capacity) const;

        // frees the leading slots marked in finished, which has one bit per slot
        void releaseFinished(std::uint32_t& finished, std::size_t capacity);

        // commits a pop to producer core
        void commitPop();

        // counts a drop for the ring buffer
        void countDrop() const;

        // pushes buffer into the ring buffer
        bool pushBytes(BufferSlot* buf, std::size_t capacity, const uint8_t* packet, uint16_t len, SlotType slot_type, TunnelLink link);

    public:
        // initialize ring buffer
        void init(uint32_t hsem_id = 0, PacketPriority priority = PacketPriority::LOW);

        // returns true if the buffer is empty, false otherwise
        bool isEmpty() const;

        // returns the number of queued slots in the ring buffer
        std::size_t size(std::size_t capacity) const;
    };

    // shared memory ring buffer implementation
    template <std::size_t Capacity>
    class RingBuffer : public RingBufferBase {
    private:
        std::array<BufferSlot, Capacity> m_buf{}; // actual buffer

    public:
        bool isFull() const { return RingBufferBase::isFull(Capacity); }
        std::size_t size() const { return RingBufferBase::size(Capacity); }

        // pushes a contiguous packet into the end of the buffer, returns false on failure
        bool push(const uint8_t* packet, uint16_t len, SlotType slot_type, TunnelLink link = TunnelLink::halow) {
            return pushBytes(m_buf.data(), Capacity, packet, len, slot_type, link);
        }

        // pushes a packet into the end of the buffer by writing directly into the slot, returns false on failure
        template <typename Fill>
        bool push(uint16_t len, SlotType slot_type, Fill&& fill) {
            if (len > MAX_FRAME_BYTES) {
                countDrop();
                return false;
            }

            BufferSlot* const slot = reserve(m_buf.data(), Capacity);
            if (slot == nullptr) {
                countDrop();
                return false;
            }

            slot->slot_type = slot_type;
            slot->len = len;
            fill(slot->packet.data());
            commitPush();
            
            return true;
        }

        // reads the front slot in place, pops if fn is not false
        template <typename Fn>
        bool pop(Fn&& fn) {
            using Ret = std::invoke_result_t<Fn, const BufferSlot&>;
            const BufferSlot* const slot = front(m_buf.data(), Capacity);
            if (slot == nullptr) {
                return false;
            }

            if constexpr (std::is_same_v<Ret, bool>) {
                if (!fn(*slot)) {
                    return false;
                }
            } else {
                fn(*slot);
            }

            commitPop();
            return true;
        }

        // offers unfinished slots oldest first until fn accepts one, so a refused slot does not block later ones
        template <typename Fn>
        bool takeFirst(std::uint32_t& finished, Fn&& fn) {
            static_assert(Capacity <= 32);
            if (isEmpty()) {
                return false;
            }
            const std::uint32_t head = m_head.load(std::memory_order_acquire);
            for (std::uint32_t index = m_tail.load(std::memory_order_relaxed); index != head; ++index) {
                const std::uint32_t slot_bit = 1U << (index % Capacity);
                if ((finished & slot_bit) != 0) {
                    continue;
                }
                if (fn(slotAt(m_buf.data(), Capacity, index), slot_bit)) {
                    finished |= slot_bit;
                    releaseFinished(finished, Capacity);
                    return true;
                }
            }
            return false;
        }
    };

    extern std::array<RingBuffer<TX_RB_CAPACITY>, NUM_PACKET_PRIORITIES> tx_ring_bufs;
    extern std::array<RingBuffer<RX_RB_CAPACITY>, NUM_PACKET_PRIORITIES> rx_ring_bufs;
    
    inline RingBuffer<TX_RB_CAPACITY>& tx_ring(PacketPriority priority) {
        return tx_ring_bufs[static_cast<std::size_t>(priority)];
    }
    inline RingBuffer<RX_RB_CAPACITY>& rx_ring(PacketPriority priority) {
        return rx_ring_bufs[static_cast<std::size_t>(priority)];
    }

    // pops one slot from the highest non-empty priority ring
    template <typename Rings, typename Fn>
    bool pop_by_priority(Rings& rings, Fn&& fn) {
        for (std::size_t i = NUM_PACKET_PRIORITIES; i-- > 0;) {
            if (rings[i].pop(fn)) {
                return true;
            }
        }
        return false;
    }

    static_assert(std::atomic<uint32_t>::is_always_lock_free);
}
