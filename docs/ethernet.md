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
- The tunnel sends over the link `tunnel_link` names in config, Wi-Fi by default, and never fails over to the other.
  - TODO classify traffic by the port rules in config, which the web page's Packet Prioritization section already edits and saves, once the 3x2 rings exist.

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
