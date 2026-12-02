#include "PacketInfo.hpp"
#include "main.h"
#include "EthDriver.hpp"
#include "RingBuffer.hpp"
#include "PacketHandler.hpp"
#include "eth_bridge.hpp"
#include <cstdint>
#include <cstring>

namespace mrover {
    // only the EthDriver rx task touches it, so it needs no mutex
    PacketHandler packet_handler;

    extern "C" {
        void ethInit() {
            EthDriver::getInstance().init();
        }

        // handles new ethernet frame
        void handleEthRx(const uint8_t* frame, uint16_t len) {
            // check for invalid frame
            if (frame == nullptr || len < 14 || len > MTU) {
                return;
            }

            // check the ethernet type (IPv4, ARP, ICMP, etc.)
            uint16_t ether_type = (static_cast<uint16_t>(frame[12]) << 8) | frame[13];

            // check if this is an IPv4 packet
            if (ether_type == 0x0800 && len >= 34) {
                uint8_t ip_proto = frame[23]; // get protocol
                uint8_t ip_tos = frame[15]; // get tos

                // if this is a udp packet with a valid type then group it
                if (ip_proto == 17 && ip_tos < NUM_PACKET_TYPES && sizeof(uint16_t) + len <= GROUP_MAX_BYTES) {
                    packet_handler.groupPacket(frame, len, static_cast<PacketType>(ip_tos));
                    return;
                }
            }

            // send all other traffic without grouping
            BufferSlot* buf_slot = tx_ring_buf.reserve();
            if (buf_slot == nullptr) {
                eth_bridge::count_drop(eth_bridge::shared.tx_ring_dropped);
                return;
            }
            buf_slot->slot_type = SlotType::SINGLE_FRAME;
            buf_slot->len = len;
            eth_bridge::copy_to_ring(buf_slot->packet.data(), frame, len);
            tx_ring_buf.push();
            eth_bridge::notify(eth_bridge::HSEM_TX_RING);
        }

        // checks the rx ring buffer periodically
        void checkRxBuf() {
            // flush groups exceeding deadline
            for (size_t i = 0; i < NUM_PACKET_TYPES; i++) {
                packet_handler.checkDeadline(static_cast<PacketType>(i));
            }

            // check for rx frames that need to be handled
            while (const BufferSlot* slot = rx_ring_buf.front()) {
                if (slot->slot_type == SlotType::SINGLE_FRAME) {
                    EthDriver::getInstance().sendFrame(slot->packet.data(), slot->len);
                } else if (slot->slot_type == SlotType::GROUPED_PACKET) {
                    packet_handler.degroupPackets(slot->packet.data(), slot->len, [](const uint8_t* frame, uint16_t len) {
                        EthDriver::getInstance().sendFrame(frame, len);
                    });
                }
                rx_ring_buf.pop();
            }
        }
    }
}
