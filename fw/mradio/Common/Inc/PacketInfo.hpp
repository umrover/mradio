#pragma once

#include <cstdint>

#define MTU 1536 // ETH header + IP payload + VLAN + CRC
// keeps a group within HaLow's 1530 bytes once the tunnel's slot type byte is added
#define GROUP_MAX_BYTES 1529
#define NUM_PACKET_PRIORITIES 3 // number of unique packet priorities

namespace mrover {
    // enum representing packet priority
    enum class PacketPriority : uint8_t {
        LOW = 0,
        MEDIUM = 1,
        HIGH = 2
    };

    // enum representing the slot type for a packet
    enum class SlotType : uint8_t {
        SINGLE_FRAME = 0, // single ethernet frame
        GROUPED_PACKET = 1 // grouped ethernet frames
    };
}