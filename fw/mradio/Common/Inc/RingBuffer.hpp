#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "PacketInfo.hpp"

#define TX_RB_CAPACITY 8 // capacity of each TX priority ring buffer
#define RX_RB_CAPACITY 4 // capacity of each RX priority ring buffer

static_assert((TX_RB_CAPACITY & (TX_RB_CAPACITY - 1)) == 0, "the indices wrap at 2^32, which must stay a slot boundary");
static_assert((RX_RB_CAPACITY & (RX_RB_CAPACITY - 1)) == 0, "the indices wrap at 2^32, which must stay a slot boundary");

namespace mrover {
    // struct for each slot in ring buffer, aligned so DMA bursts into it never cross a 1 KB boundary
    struct alignas(32) BufferSlot {
        std::array<uint8_t, MTU> packet{}; // raw packet
        uint16_t len = 0; // length of the packet
        SlotType slot_type = SlotType::SINGLE_FRAME; // single frame or grouped frames
    };

    // shared memory ring buffer implementation
    class RingBufferBase {
    protected:
        std::atomic<uint32_t> m_head{0}; // head index
        std::atomic<uint32_t> m_tail{0}; // tail index
        uint32_t m_hsem{0}; // hardware semaphore notified on push
        PacketPriority m_priority{PacketPriority::LOW}; // priority ring index for drop stats

        bool isFull(std::size_t capacity) const;
        BufferSlot* reserve(BufferSlot* buf, std::size_t capacity);
        void commitPush();
        const BufferSlot* front(const BufferSlot* buf, std::size_t capacity) const;
        void commitPop();
        void countDrop() const;
        bool pushBytes(BufferSlot* buf, std::size_t capacity, const uint8_t* packet, uint16_t len,
                       SlotType slot_type);

    public:
        void init(uint32_t hsem_id = 0, PacketPriority priority = PacketPriority::LOW);
        bool isEmpty() const;
    };

    // shared memory ring buffer implementation
    template <std::size_t Capacity>
    class RingBuffer : public RingBufferBase {
    private:
        std::array<BufferSlot, Capacity> m_buf{}; // actual buffer

    public:
        bool isFull() const { return RingBufferBase::isFull(Capacity); }

        // pushes a contiguous packet into the end of the buffer using FIFO order, returns false on failure
        bool push(const uint8_t* packet, uint16_t len, SlotType slot_type = SlotType::SINGLE_FRAME) {
            return pushBytes(m_buf.data(), Capacity, packet, len, slot_type);
        }

        // pushes a packet into the end of the buffer by writing directly into the slot, returns false on failure
        template <typename Fill>
        bool push(uint16_t len, SlotType slot_type, Fill&& fill) {
            if (len > MTU) {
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
            static_assert(std::is_void_v<Ret> || std::is_same_v<Ret, bool>,
                          "pop callback must return void or bool");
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
    };

    static_assert(std::atomic<uint32_t>::is_always_lock_free);

    // frames from ethernet toward the radios, CM4 pushes and CM7 pops
    extern std::array<RingBuffer<TX_RB_CAPACITY>, NUM_PACKET_PRIORITIES> tx_ring_bufs;
    // frames from the radios toward ethernet, CM7 pushes and CM4 pops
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
}
