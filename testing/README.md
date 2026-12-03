# Throughput tests

These measure traffic through the Ethernet ports and the tunnel between the radios, with the normal firmware.

## Tunnel throughput

`tunnel_rate.py` measures the Ethernet tunnel.

- Plug the PC into the base's port with an address in `192.168.1.0/24`, and plug in the rover's ST-LINK.
- Each rate given in Mbps gets one window of paced 1500-byte UDP to the rover's control port, which drops them without a reply.
  - Every packet is for the rover's MAC, so every one crosses the tunnel.
- The rover's `eth: tunnel` counter over the window gives the received rate, so lost replies cannot skew it.
- `--target` picks another far radio, `--console` its ST-LINK when both are plugged in, and `--seconds` the window length.
- The tunnel uses Wi-Fi while it is up, so HaLow is measured only with Wi-Fi down.

```sh
./tunnel_rate.py 20 40 60 80 100
```

## iperf3 through the radios

`iperf3_recv.sh` and `iperf3_send.sh` run iperf3 across the tunnel from one PC with two Ethernet ports, one cabled to each radio.

- iperf3 comes from `sudo dnf install iperf3`.
- The near port needs an address in `192.168.1.0/24` other than the radios' `.10` and `.11`, such as `192.168.1.20/24`.
- `iperf3_recv.sh [far nic]` moves the far port into a network namespace and runs the iperf3 server there at `192.168.1.21`.
  - Without a nic it lists the wired interfaces with their addresses and asks which one.
  - Without the namespace, traffic between two of the PC's own addresses goes over loopback and never reaches the radios.
  - It asks for sudo, and Ctrl-C deletes the namespace, which hands the port back down and without an address.
- `iperf3_send.sh <Mbps|tcp> [seconds]` sends 1500-byte UDP at that rate, or TCP, for 10 s by default.
  - It sends to the address `iperf3_recv.sh` is serving on, which that script leaves in `$XDG_RUNTIME_DIR/mradio_far_address` while it runs.
  - With the receiver on another machine it sends to `192.168.1.21`, the receiver's default, so neither operator has to pass an address.
  - `--to <receiver ip>` in front sends somewhere else. A receiver given another address prints the `--to` command to use.
  - Options after the seconds go to iperf3, such as `-R` for the far side to send.
  - It refuses a receiver address that belongs to the PC.
- Read the receiver's lines for UDP, since the sender's only show what it offered.
- TCP acks share the air with the data, so TCP rates sit below the UDP ones.

```sh
./iperf3_recv.sh
./iperf3_send.sh 50
./iperf3_send.sh tcp 30 -R
```

## Bench knobs

- The firmware reads a small block at `0x3800FFF8`, the last 8 bytes of SRAM4, which a debugger can write while it runs.
  - The first word must be `0x4B4E4F42`.
  - The next three bytes are reserved, and the last byte turns HaLow traveling pilots off when it is 0.
  - A value survives a reset, so it also covers the next association.
- For example, this sends without traveling pilots.

```sh
STM32_Programmer_CLI -c port=SWD sn=<serial> mode=HOTPLUG -w32 0x3800FFF8 0x4B4E4F42 0x00FFFFFF
```

- Writing `0xFFFFFFFF` as the second word, or a power cycle, sends with them again when the peer supports them.
