#include "PacketInfo.hpp"
#include "main.h"
#include "EthDriver.hpp"
#include "RingBuffer.hpp"
#include "PacketHandler.hpp"
#include "EthBridge.hpp"
#include <cstdint>
#include <cstring>

namespace mrover {
    PacketHandler packet_handler;
    FrameClassifier frame_classifier;

    extern "C" {
        // initialize ethernet driver
        void ethInit() {
            EthDriver::getInstance().init();
        }

        // handles new ethernet frame
        void handleEthRx(const uint8_t* frame, uint16_t len) {
            // check for invalid frame
            if (frame == nullptr || len < 14 || len > MAX_FRAME_BYTES) {
                return;
            }

            // group udp packets by priority and link, non-udp packets are high by default
            const ClassifiedFrame classified = frame_classifier.classify(frame, len);
            if (classified.is_udp && sizeof(uint16_t) + len <= GROUP_MAX_BYTES) {
                packet_handler.groupPacket(frame, len, classified.priority, classified.link);
                return;
            }

            // push packet if it should not be grouped
            tx_ring(classified.priority).push(frame, len, SlotType::SINGLE_FRAME, classified.link);
        }

        // checks the rx ring buffers periodically
        void checkRxBuf() {
            // flush groups exceeding deadline in priority order
            for (size_t i = NUM_PACKET_PRIORITIES; i-- > 0;) {
                for (const TunnelLink link : {TunnelLink::halow, TunnelLink::wifi}) {
                    packet_handler.checkDeadline(static_cast<PacketPriority>(i), link);
                }
            }

            // drain rx ring buffers in priority order
            while (pop_by_priority(rx_ring_bufs, [](const BufferSlot& slot) {
                if (slot.slot_type == SlotType::SINGLE_FRAME) {
                    EthDriver::getInstance().sendFrame(slot.packet.data(), slot.len);
                } else if (slot.slot_type == SlotType::GROUPED_PACKET) {
                    PacketHandler::degroupPackets(slot.packet.data(), slot.len, [](const uint8_t* frame, uint16_t len) {
                        EthDriver::getInstance().sendFrame(frame, len);
                    });
                }
            })) {}
        }
    }
}
