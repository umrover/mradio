# Ethernet bridge

## Packet grouping

- The grouping code is Nate's from `ethernet_dev`, in `Common/Inc/PacketHandler.hpp` and `Common/Inc/PacketInfo.hpp`.
- CM4 runs the MAC in promiscuous mode and sorts each received frame.
  - UDP over IPv4 with a TOS byte of 0, 1 or 2 is grouped by that value as camera, telemetry or command.
  - Everything else crosses to CM7 alone.
- A group is a run of frames, each behind a 2-byte little-endian length, up to 1529 bytes in all.
  - That keeps a group within HaLow's 1530 bytes once the tunnel adds its slot type byte.
  - It is sent when the next frame would not fit, or 10 ms after its first frame.
  - A frame too big to fit a group alone crosses as a single frame.
- Each `BufferSlot` in the SRAM4 rings says whether it holds one frame or a group.
- CM7 ungroups and hands each frame to lwIP until the radio tunnel below exists.
- CM4 ungroups anything CM7 sends it before putting the frames on the wire.
- Ordinary traffic has a TOS of 0, so every plain UDP datagram counts as camera and waits up to 10 ms.
  - On the bench, UDP with TOS 0 to 2 took about 11.8 ms to answer against 1.3 ms for TOS 4.

## Layer 2 tunnel

- CM7 bridges the Ethernet port to the peer radio, so both Ethernet sides share one subnet and hosts need no setup.
  - Each frame, or each of Nate's groups, rides inside an Ethernet frame from this radio to the peer radio on the chosen link, behind one byte saying which it is.
  - That outer frame has EtherType `0x88B5`, one of IEEE 802's two values for local experiments, and goes straight to the radio driver's `linkoutput`.
  - The peer radio's MAC comes from lwIP's ARP entry for its address on that link, which the 1 s heartbeats keep fresh.
  - lwIP hands the EtherType to `eth.cpp` through `LWIP_HOOK_UNKNOWN_ETH_PROTOCOL`, which drops frames that did not come from a peer radio's MAC.
  - The peer unwraps it onto its Ethernet port, and into its own lwIP when the frame is for its MAC or is broadcast or multicast.
- The tunnel carries no IP or UDP header, since the two radios are always one hop apart and the EtherType alone marks tunnel traffic.
- Frames from the port go to lwIP when they are for the radio's MAC, and over the tunnel when they are not.
  - Broadcast and multicast go both ways.
- lwIP's own frames go over the tunnel when the destination MAC was last heard from the peer, and out the port otherwise.
  - The radio learns those MACs from the tunnel and forgets them after 5 minutes.
- The bridge's netif counts as linked while the port or the tunnel is up, so a radio with no cable still answers through the tunnel.
- `eth: tunnel` lines on the console count packets sent, received, dropped for no link and failed.
- The tunnel uses Wi-Fi while it is up and HaLow otherwise, and is not configurable.
  - TODO per-class link selection, with control and telemetry over HaLow and camera over Wi-Fi, set from the web page's Packet Prioritization section.

## Frame size

- Hosts keep the default MTU of 1500.
- A full host frame is 1514 bytes, so the tunnel carries 1515 after the slot type byte, and a full group 1530.
- Each radio's limit on those bytes is fixed in `eth.cpp`, and a bigger one is dropped and counted as failed, since nothing splits it.
- The MM6108 on firmware 2.1.1 carried 1530 bytes whole after the radio's Ethernet header and dropped 1531, so HaLow's limit is 1530.
  - Morselib allows 2346, so the limit is inside the chip's firmware.
- Wi-Fi carried 1565 bytes whole, so its limit is 1565.
  - The SDIO copy buffer in `cybsp.h` holds up to 2000, and nothing past 1565 has been tested.
- So every host packet crosses either radio as one frame on the air.

## Backpressure

- The tunnel uses at most 12 frames of WHD's 16-frame queue, and stops while HaLow's packet pool is paused.
  - The rest stays for heartbeats and ARP, so a saturated link is not marked down and failed over to HaLow.
- A frame the radio cannot take stays at the head of the ring.
  - WHD wakes the bridge each time it frees a frame, and HaLow is retried every 1 ms.
  - The ring then fills, and CM4 drops the excess at the port.

## Bench results, 2026-12-01

- The PC on the base's port sent paced 1500-byte UDP to the rover's own address, so every packet crossed the tunnel.
- The rover's own count of tunnel packets received gave the rate, so lost replies could not skew it.
- Wi-Fi at 20 dBm with an MTU of 1565 carried 95 Mbps one way, the full rate of the 100 Mbps port, with the base's CM7 46% idle.
  - With the rover answering every packet, the replies took enough airtime to cap the forward rate at about 75 Mbps.
  - The link test's own flood from the base reached 122 Mbps, so the air has room past the port.
- HaLow at 8 MHz with an MTU of 1500 carried everything to 11 Mbps and levelled off at 11 to 12 Mbps when offered more, with every full packet split.
  - One-way runs on a later boot swung between 5 and 13 Mbps, the per-boot slow mode seen before.
- Full 1500-byte pings crossed both radios, at about 3 ms on Wi-Fi and 11 ms on HaLow.
- Getting there took these fixes, in order.
  - Backpressure stopped overload from failing Wi-Fi over to HaLow.
  - 12 receive descriptors stopped the MAC's FIFO overflowing.
  - DMA2 copies replaced CM4's own copies into AXI SRAM, which had pinned CM4 at 100%.
  - Sending slots by reference and caching the block on CM7 halved CM7's share of the work.
- The base board reset itself from supply sag at 60 Mbps and up until it moved to a battery.
- The rover once failed to boot because CM4 took longer than CubeMX's 0xFFFF polls to reach stop mode, so CM7 now polls up to 0x7FFFFF.
- The AP's Wi-Fi bus once failed to wake after Wi-Fi sat idle, the same `whd_kso_enable failed` fault seen before on the rover board.

## Bench results, 2026-12-02

- The tunnel moved from UDP to the raw EtherType frame, with HaLow capped at 1 dBm as on 2026-12-01.
- Wi-Fi carried 95 Mbps one way with no loss, the same as before.
- With the base's Wi-Fi chip powered off, 1500-byte pings with fragmentation forbidden crossed HaLow at about 9 ms.
- HaLow carried everything to 12 Mbps and levelled off at 12.7 to 13 Mbps when offered 20, against 11 to 12 Mbps while every packet was split.
- 200-byte UDP crossed HaLow about 4.5 frames to a group with no failures.
- TODO the base reset itself several times when its Wi-Fi bus died while the tunnel was busy.
  - The reset comes from `MMOSAL_ASSERT(ok)` in `mmhal_wlan_spi_write_chunk_dma`, where the HaLow SPI DMA did not finish within its 10 ms wait.
  - gdb caught it in morselib's driver task writing a TX page.
  - HaLow saturated on its own for 40 s did not reset it, so whatever holds off the DMA interrupt comes with the Wi-Fi bus failing.
