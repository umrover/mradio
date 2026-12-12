#include "PacketHandler.hpp"
#include "PacketInfo.hpp"
#include "stm32h7xx_hal.h"
#include <cstdint>
#include <cstring>

namespace mrover {
    // groups ethernet frame into group_buf slot of its priority
    void PacketHandler::groupPacket(const uint8_t* frame, uint16_t len, PacketPriority priority, TunnelLink link) {
        size_t slot = static_cast<size_t>(priority);
        uint16_t subframe_size = sizeof(len) + len;

        // check if packet is valid
        if (subframe_size > GROUP_MAX_BYTES) {
            return;
        }

        // check if flush is needed
        if (subframe_size + group_buf[slot].len > GROUP_MAX_BYTES || group_buf[slot].link != link) {
            flushGroup(priority);
        }

        // check for fresh group
        if (group_buf[slot].len == 0) {
            group_buf[slot].initial_time = HAL_GetTick();
            group_buf[slot].link = link;
        }

        // write length header
        std::memcpy(group_buf[slot].payload + group_buf[slot].len, &len, sizeof(len));
        group_buf[slot].len += sizeof(len);

        // write frame
        std::memcpy(group_buf[slot].payload + group_buf[slot].len, frame, len);
        group_buf[slot].len += len;
    }

    // check if a group has reached its deadline, flush the group if so
    void PacketHandler::checkDeadline(PacketPriority priority) {
        size_t slot = static_cast<size_t>(priority);
        uint32_t current_time = HAL_GetTick();

        if (group_buf[slot].len > 0 && (current_time - group_buf[slot].initial_time >= GROUPING_DEADLINE)) {
            flushGroup(priority);
        }
    }

    // flushes a packet group to its tx buffer
    void PacketHandler::flushGroup(PacketPriority priority) {
        size_t slot = static_cast<size_t>(priority);

        // check slot has data
        if (group_buf[slot].len == 0) {
            return;
        }

        tx_ring(priority).push(group_buf[slot].payload, group_buf[slot].len, SlotType::GROUPED_PACKET);

        // reset group slot
        group_buf[slot].len = 0;
        group_buf[slot].initial_time = 0;
    }
}