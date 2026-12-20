# Ethernet bridge

## Packet grouping

- The grouping code is Nate's from `ethernet_dev`, in `Common/Inc/PacketHandler.hpp` and `Common/Inc/PacketInfo.hpp`.
- CM4 runs the MAC in promiscuous mode and gives each received frame a priority and a link from the port rules in config, see `FrameClassifier` in `Common/Src/PortRule.cpp`.
  - UDP over IPv4 takes the highest priority among the rules matching its destination port, and HaLow when any of them names it.
  - UDP that matches no rule is low and goes over Wi-Fi.
  - Later fragments of a UDP datagram follow its first fragment, the only one that carries the port.
  - Everything else is high, goes over HaLow and crosses to CM7 alone.
- UDP is grouped by priority and link, so every frame in a group is bound for the same radio.
- A group is a run of frames, each behind a 2-byte little-endian length, up to 1529 bytes in all.
  - That keeps a group within HaLow's 1530 bytes once the tunnel adds its slot type byte.
  - It is sent when the next frame would not fit, or 10 ms after its first frame.
  - A frame too big to fit a group alone crosses as a single frame.
- Frames cross the cores in one ring per priority each way, and each side drains the highest priority ring that holds a frame first.
- Each `BufferSlot` in the rings says whether it holds one frame or a group, and toward the radios which link it goes over.
- CM7 tunnels a group whole, and only ungroups it to find the frames for its own lwIP.
- The peer's CM7 ungroups it the same way, then queues it whole toward its port at the priority its own rules give the first frame bound for the port.
  - lwIP's own frames toward the port are classified the same way.
  - The rules are saved per radio and not synced, so each radio orders traffic by its own rules.
- CM4 ungroups anything CM7 sends it before putting the frames on the wire.
- Every UDP datagram waits up to 10 ms for its group to fill, whatever its priority.
  - On the bench, grouped UDP took about 11.8 ms to answer against 1.3 ms for ungrouped traffic.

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
- The tunnel sends each frame from the port over the link its port rule names, and never fails over to the other.
  - lwIP's own frames are the exception. They go over Wi-Fi, or HaLow while Wi-Fi is down.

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

- The tunnel uses at most 12 frames of WHD's 16-frame queue, and at most 60 of the 64 blocks in HaLow's packet pool.
  - The rest stays for heartbeats and ARP, so a saturated link is not marked down.
- Over HaLow, tunnel frames go out at TID 0 and the radio's own frames at TID 7, which morselib sends first.
  - At long range the queued tunnel frames take seconds to drain, longer than the 3 s a link may go without a reply.
- A frame the radio cannot take stays in its ring, and CM7 skips past it to frames for the other link.
  - The two links share each priority's 16 slots, so a stall that fills a ring still blocks the other link at that priority.
  - WHD wakes the bridge each time it frees a frame, and HaLow is retried every 1 ms.
  - The ring then fills, and CM4 drops the excess at the port.
