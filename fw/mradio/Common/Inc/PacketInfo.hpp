#pragma once

#include <cstddef>
#include <cstdint>

namespace mrover {
// enum representing packet priority
enum class PacketPriority : uint8_t { LOW = 0, MEDIUM = 1, HIGH = 2 };

constexpr std::size_t NUM_PACKET_PRIORITIES = 3;

// 1522-byte VLAN frame with CRC, rounded up to whole 32
constexpr std::uint16_t MAX_FRAME_BYTES = 1536;

// halow max is 1530, minus one byte for slot type
constexpr std::uint16_t GROUP_MAX_BYTES = 1529;

// enum representing the slot type for a packet
enum class SlotType : uint8_t {
    SINGLE_FRAME = 0,  // single ethernet frame
    GROUPED_PACKET = 1 // grouped ethernet frames
};
} // namespace mrover
