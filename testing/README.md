# Range and throughput tests

These measure the link between the radios with the normal firmware.

## Range test

`range_log.py` logs a drive into one file on the car laptop, and `range_report.py` turns that file into plots and a map.

- Plug the car laptop into the rover's Ethernet port with an address in `192.168.1.0/24`, such as `192.168.1.20/24`.
- Plug in the GPS, and the rover's ST-LINK to capture its console too. The base needs only power.
- Reading the ports needs the `dialout` group: `sudo usermod -aG dialout $USER`, then log out and back in.
- `./range_log.py` lists the serial ports and asks which is the GPS and which is a console.
  - It then prints the `--gps` and `--console` flags that skip the questions next time.
- It polls `/api/status` on both radios 4 times a second, `--poll-hz` to change it.
  - The base answers through the tunnel, so a failed poll of the base is a tunnel outage.
- It asks the GPS for 5 fixes a second, `--gps-hz` to change it. The screen shows the rate the GPS really sends.
- Keys while it runs:
  - `b` takes the current fix as the base point. `--base-point LAT,LON` sets it from the start instead.
  - `m` saves a mark with a note, such as a landmark or where a link dropped.
  - `l` turns the load on and off.
  - `q` stops.
- `--load MBPS` sends paced UDP to the base's control port, which drops it without a reply.
  - The tunnel's throughput is then the base's `rx Mbps`, and the rover's `tx Mbps` is what it sent.
  - The polls of the base queue behind the load, so a load above what the link carries stops the base answering.
  - The screen then says the load is likely saturating it rather than calling the base unreachable, as long as the rover still reports a link up.
  - The rover's `tx Mbps` keeps showing the rate while the base is silent.
- Keep the load low while measuring range, and press `l` for short bursts above the link's rate to measure throughput.
  - Set `tunnel_link` on the web page to pick which link the load crosses, since the tunnel never uses both.
  - Wi-Fi carries up to about 95 Mbps, the limit of the 100 Mbps Ethernet port, and HaLow about 19 Mbps at 8 MHz on the bench.
  - Mark each burst with `m` so the plots show where it was.
- Each run is `runs/<date>-<time>[-name].jsonl`, `--name` adds the name.
  - Every line is one record with the laptop's Unix time `t` and its source `src`.
  - Sources: `meta` with both radios' config, `status:<radio>` with the whole status answer or the error, `gps` and `console:<radio>` with raw lines, then `base`, `mark`, `load` and `event`.
  - Each line is written and flushed as it comes, so a crash keeps everything before it.
- `./range_report.py [run]` reads a run, the newest by default, into a folder of the same name.
  - `time.png` plots distance, RSSI, SNR, MCS, Mbps from rover to base and tx loss over time.
    - Red spans are where the rover reported no link up.
    - Gray spans are where the base stopped answering, which includes polls starved by the load.
    - Dashed lines are radio restarts, dotted lines are marks.
  - `distance.png` plots RSSI, Mbps from rover to base and MCS against distance while each link was up.
  - Mbps from rover to base is drawn solid for what the rover sent and dashed for what the base received.
  - `track.geojson` colors the drive green on Wi-Fi, amber on HaLow only and red with no link up. Open it in geojson.io or QGIS.
  - `summary.txt` has the furthest distance each link stayed up, the outages, the unanswered base polls and each radio restart with its reset reason.
- The byte counters count whole radio frames, so the rates include each frame's outer Ethernet header, about 1% over the IP payload.
- `python3 test_range_log.py` checks the GPS parsing and the rate math.

```sh
./range_log.py --name drive1 --load 2
./range_report.py
```

## Tunnel throughput

`tunnel_rate.py` measures the Ethernet tunnel.

- Plug the PC into the base's port with an address in `192.168.1.0/24`, and plug in the rover's ST-LINK.
- Each rate given in Mbps gets one window of paced 1500-byte UDP to the rover's control port, which drops them without a reply.
  - Every packet is for the rover's MAC, so every one crosses the tunnel.
- The rover's `eth: tunnel` counter over the window gives the received rate, so lost replies cannot skew it.
- `--target` picks another far radio, `--console` its ST-LINK when both are plugged in, and `--seconds` the window length.
- The tunnel sends over the link `tunnel_link` names in config, so set it to `halow` to measure HaLow.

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
