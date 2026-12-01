#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "PacketInfo.hpp"

#define RB_CAPACITY 16 // capacity of the ring buffer

static_assert((RB_CAPACITY & (RB_CAPACITY - 1)) == 0, "the indices wrap at 2^32, which must stay a slot boundary");

namespace mrover {
    // struct for each slot in ring buffer, aligned so DMA bursts into it never cross a 1 KB boundary
    struct alignas(32) BufferSlot {
        std::array<uint8_t, MTU> packet{}; // raw packet
        uint16_t len = 0; // length of the packet
        SlotType slot_type = SlotType::SINGLE_FRAME; // single frame or grouped frames
    };

    // shared memory ring buffer implementation
    class RingBuffer {
    private:
        std::atomic<uint32_t> m_head{0}; // head index
        std::atomic<uint32_t> m_tail{0}; // tail index
        std::array<BufferSlot, RB_CAPACITY> m_buf{}; // actual buffer

    public:
        // initialize ring buffer
        void init();

        // returns true if the buffer is full, false otherwise
        bool isFull() const;

        // returns true if the buffer is empty, false otherwise
        bool isEmpty() const;

        // returns the next free slot to fill in place, nullptr when full
        BufferSlot* reserve();

        // publishes the slot from reserve() to the other core
        void push();

        // returns the oldest slot to read in place, nullptr when empty
        const BufferSlot* front() const;

        // frees the slot from front()
        void pop();
    };

    static_assert(std::atomic<uint32_t>::is_always_lock_free);

    // frames from ethernet toward the radios, CM4 pushes and CM7 pops
    extern RingBuffer tx_ring_buf;
    // frames from the radios toward ethernet, CM7 pushes and CM4 pops
    extern RingBuffer rx_ring_buf;
}
