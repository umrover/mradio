# Ethernet bridge

## Packet grouping

- The grouping code is Nate's from `ethernet_dev`, in `Common/Inc/PacketHandler.hpp` and `Common/Inc/PacketInfo.hpp`.
- CM4 runs the MAC in promiscuous mode and sorts each received frame.
  - UDP over IPv4 with a TOS byte of 0, 1 or 2 is grouped by that value as camera, telemetry or command.
  - Everything else crosses to CM7 alone.
- A group is a run of frames, each behind a 2-byte little-endian length, up to 1536 bytes in all.
  - It is sent when the next frame would not fit, or 10 ms after its first frame.
- Each `BufferSlot` in the SRAM4 rings says whether it holds one frame or a group.
- CM7 ungroups and hands each frame to lwIP until the radio tunnel below exists.
- CM4 ungroups anything CM7 sends it before putting the frames on the wire.
- Ordinary traffic has a TOS of 0, so every plain UDP datagram counts as camera and waits up to 10 ms.
  - On the bench, UDP with TOS 0 to 2 took about 11.8 ms to answer against 1.3 ms for TOS 4.

## Planned layer 2 tunnel

- The plan is to carry whole Ethernet frames, or groups of them, inside UDP between the two radios and unwrap them on the far side.
  - The rover and base Ethernet sides then share one subnet, which ROS 2 multicast discovery needs.
  - The radio links only ever carry traffic between the two radios' own addresses, so a HaLow station never forwards frames for other MACs.
- Frames for the radio itself, such as its web page and ARP for its address, still go to lwIP.

## MTU limit for the tunnel

- The radio must be plug and play, so hosts keep the default MTU of 1500 and the tunnel has to carry full 1500-byte packets.
- A full packet with its 14-byte Ethernet header and 28 bytes of outer IP and UDP is 1542 bytes, over the radios' 1500.
- Fragmenting works today, since lwIP has IP fragmentation and reassembly on.
  - Each full packet then costs two frames on the air, which hurts HaLow most because its limit is per frame.
  - lwIP holds at most 5 packets in reassembly, so `MEMP_NUM_REASSDATA` and `IP_REASS_MAX_PBUFS` need raising for full rate.
- Raising both radios' MTU to about 1550 avoids the split.
  - HaLow needs a patch to `netif->mtu` in Morse's `mmnetif.c`, and the MM6108's packet page, which its firmware reports at boot, must hold the bigger frame.
  - Wi-Fi needs `WHD_PAYLOAD_MTU` set in `wifi.cmake` and the SDIO copy buffer in `cybsp.h` grown past 1600 bytes, and the chip must accept the frame.
- The plan is to fragment as the fallback and raise each link's MTU where its chip allows.
- None of this is done yet.
