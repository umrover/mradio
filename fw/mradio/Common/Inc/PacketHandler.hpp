#pragma once

#include <cstdint>
#include <cstring>
#include "PacketInfo.hpp"
#include "RingBuffer.hpp"
#include "TunnelLinks.hpp"

#define GROUPING_DEADLINE 10 // deadline in ms before a group is flushed

namespace mrover {
    // struct for a slot in the grouping buffer
    struct GroupSlot {
        alignas(32) uint8_t payload[MAX_FRAME_BYTES] = {};
        uint32_t initial_time = 0;
        uint16_t len = 0;
        TunnelLink link = TunnelLink::halow;
    };

    // class for handling grouping and degrouping packets
    class PacketHandler {
    private:
        // grouping buffer per packet priority
        GroupSlot group_buf[NUM_PACKET_PRIORITIES];

        // flushes a packet group to its tx buffer
        void flushGroup(PacketPriority priority);

    public:
        // default packet handler constructor
        PacketHandler() = default;

        // groups packet, flushes current group to its tx buffer if size will exceed GROUP_MAX_BYTES or the link differs
        void groupPacket(const uint8_t* frame, uint16_t len, PacketPriority priority, TunnelLink link);

        // check if a group has reached its deadline, flush the group if so
        void checkDeadline(PacketPriority priority);

        // degroups container into individual ethernet frames
        template <typename Callback>
        void degroupPackets(const uint8_t* grouped_packet, uint16_t total_len, Callback&& callback) {
            size_t offset = 0;

            while (offset + sizeof(uint16_t) <= total_len) {
                uint16_t frame_len;
                std::memcpy(&frame_len, grouped_packet + offset, sizeof(frame_len));
                offset += sizeof(frame_len);

                if (offset + frame_len > total_len) {
                    break;
                }

                callback(grouped_packet + offset, frame_len);
                offset += frame_len;
            }
        }
    };
}
