#pragma once

#include <array>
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
    };

    // class for handling grouping and degrouping packets
    class PacketHandler {
    private:
        // grouping buffer per packet priority and link
        std::array<std::array<GroupSlot, NUM_TUNNEL_LINKS>, NUM_PACKET_PRIORITIES> group_buf{};

        GroupSlot& groupFor(PacketPriority priority, TunnelLink link) {
            return group_buf[static_cast<std::size_t>(priority)][static_cast<std::size_t>(link)];
        }

        // flushes a packet group to its tx buffer
        void flushGroup(PacketPriority priority, TunnelLink link);

    public:
        // default packet handler constructor
        PacketHandler() = default;

        // groups packet, flushes current group to its tx buffer if size will exceed GROUP_MAX_BYTES
        void groupPacket(const uint8_t* frame, uint16_t len, PacketPriority priority, TunnelLink link);

        // check if a group has reached its deadline, flush the group if so
        void checkDeadline(PacketPriority priority, TunnelLink link);

        // degroups container into individual ethernet frames
        template <typename Callback>
        static void degroupPackets(const uint8_t* grouped_packet, uint16_t total_len, Callback&& callback) {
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
