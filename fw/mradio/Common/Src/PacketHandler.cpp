#include "PacketHandler.hpp"
#include "PacketInfo.hpp"
#include "stm32h7xx_hal.h"
#include <cstdint>
#include <cstring>

namespace mrover {
    // groups ethernet frame into group_buf slot of its priority and link
    void PacketHandler::groupPacket(const uint8_t* frame, uint16_t len, PacketPriority priority, TunnelLink link) {
        GroupSlot& group = groupFor(priority, link);
        uint16_t subframe_size = sizeof(len) + len;

        // check if packet is valid
        if (subframe_size > GROUP_MAX_BYTES) {
            return;
        }

        // check if flush is needed
        if (subframe_size + group.len > GROUP_MAX_BYTES) {
            flushGroup(priority, link);
        }

        // check for fresh group
        if (group.len == 0) {
            group.initial_time = HAL_GetTick();
        }

        // write length header
        std::memcpy(group.payload + group.len, &len, sizeof(len));
        group.len += sizeof(len);

        // write frame
        std::memcpy(group.payload + group.len, frame, len);
        group.len += len;
    }

    // check if a group has reached its deadline, flush the group if so
    void PacketHandler::checkDeadline(PacketPriority priority, TunnelLink link) {
        GroupSlot& group = groupFor(priority, link);
        uint32_t current_time = HAL_GetTick();

        if (group.len > 0 && (current_time - group.initial_time >= GROUPING_DEADLINE)) {
            flushGroup(priority, link);
        }
    }

    // flushes a packet group to its tx buffer
    void PacketHandler::flushGroup(PacketPriority priority, TunnelLink link) {
        GroupSlot& group = groupFor(priority, link);

        // check slot has data
        if (group.len == 0) {
            return;
        }

        tx_ring(priority).push(group.payload, group.len, SlotType::GROUPED_PACKET, link);

        // reset group slot
        group.len = 0;
        group.initial_time = 0;
    }
}