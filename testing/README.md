# Range and speed tests

These measure the link between the radios with the normal firmware.

- The range test runs while driving and logs whether each link is up, its signal and the distance to the base.
- The speed test runs stopped at a few distances, with iperf3 between a laptop on each radio.
  - Moving changes the distance during a measurement.
  - A load above the link's rate stops the base answering `range_log.py`'s polls, so the range test cannot see what arrived.

## Before either test

- `tunnel_link` on the web page picks the one link the tunnel crosses.
  - There is no fallback, so with that link down the far radio is unreachable even when the other link is up.
  - Set it to `halow` for the range test, so the base stays reachable past Wi-Fi range.
  - Set it to the link being measured for the speed test.

## Range test, moving

`range_log.py` logs a drive into one file on the car laptop, and `range_report.py` turns that file into plots and a map.

- Plug the car laptop into the rover's Ethernet port with an address in `192.168.1.0/24`, such as `192.168.1.20/24`.
- Plug in the GPS, and the rover's ST-LINK to capture its console too. The base needs only power.
- Reading the ports needs the `dialout` group: `sudo usermod -aG dialout $USER`, then log out and back in.
- `./range_log.py` lists the serial ports and asks which is the GPS and which is a console.
  - It then prints the `--gps` and `--console` flags that skip the questions next time.
- `--rover` and `--base` default to `192.168.1.11` and `192.168.1.10`.
  - Pass the car's radio as `--rover` when it is the other one, since the tool only goes by address.
  - The rover answers in a few ms because it is on the cable, which shows on the first screen.
- It polls `/api/status` on both radios 4 times a second, `--poll-hz` to change it.
  - The base answers through the tunnel, so a failed poll of the base is a tunnel outage.
- It asks the GPS for 5 fixes a second, `--gps-hz` to change it. The screen shows the rate the GPS really sends.
- Keys while it runs:
  - `b` takes the current fix as the base point. `--base-point LAT,LON` sets it from the start instead.
  - `m` saves a mark with a note, such as a landmark or where a link dropped.
  - `l` turns the load on and off.
  - `q` stops.
- `--load MBPS` sends paced UDP to the base's control port, which drops it without a reply.
  - It gives the link steady traffic, so `mcs` and tx loss have something to measure.
  - Keep it near 0.5 Mbps, since HaLow at 8 MHz carries only about 2 Mbps at MCS0 near the edge.
  - The polls of the base queue behind the load, so a load above what the link carries stops the base answering.
  - The screen then says the load is likely saturating it rather than calling the base unreachable, as long as the rover still reports a link up.
- Mark each link drop and recovery with `m` so the plots show where it was.
- `--web` shows the live view in a browser at `http://127.0.0.1:8080/` instead of the terminal, `--web PORT` for another port.
  - It logs the same file, and the terminal view stays the default as the fallback.
  - The page adds a map of the track and charts of distance, RSSI, SNR, MCS, Mbps and tx loss over the last 5, 15 or 60 minutes or the whole run.
  - The track is green on Wi-Fi, amber on HaLow only and red with no link up, with distance rings around the base.
  - The buttons do what the keys do, and the page takes `b`, `m` and `l` too. Moving a base that is already set takes a second press.
  - Ctrl-C in the terminal stops the run, so closing or reloading the page loses nothing.
  - The page only answers on this laptop, since it serves on `127.0.0.1`.
- The map draws satellite tiles when it has them, from `--tiles DIR` laid out as `z/x/y.png`.
  - Without `--tiles` it uses `testing/tiles`, which `download_offline_maps.py` fills and git ignores, when that exists.
  - Download the area before leaving, such as `./download_offline_maps.py --large`, since the car has no internet.
  - `--dry-run` prints the tile count without downloading. Rerunning skips tiles already on disk.
  - That cache keeps fewer high zoom levels far from its center, so the map scales up a coarser tile where a fine one is missing.
  - Without tiles the track still draws on a plain background with the rings and a scale bar.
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
./range_log.py --name drive1 --load 0.5 --web
./range_report.py
```

## Speed test, stopped

`speed_recv.sh` and `speed_send.sh` run iperf3 across the tunnel.

- iperf3 comes from `sudo dnf install iperf3`.
- In the field a laptop at the base receives and the car laptop sends.
  - `./speed_recv.sh` on the base laptop serves at `192.168.1.21`, and `./speed_send.sh` on the car laptop sends there without being told.
  - The base laptop's port keeps its own address for the web pages, such as `192.168.1.22/24`, which must not be `.21`.
  - The car laptop needs an address in `192.168.1.0/24` other than `.10`, `.11` and `.21`, such as `192.168.1.20/24`.
- Stop at a few distances, such as 100 m, 300 m, 600 m, 1 km and the edge, and run UDP and TCP at each.
  - Offer UDP above the link's rate, about 100 Mbps on Wi-Fi and 25 on HaLow, so the receiver shows the most the link carries.
  - Run `range_log.py` alongside without `--load` and press `m` at each stop, so the distance and signal sit next to the result.
- On the bench, one PC with two Ethernet ports does both, one port cabled to each radio.
  - The near port needs an address in `192.168.1.0/24` other than the radios' `.10` and `.11`, such as `192.168.1.20/24`.
- `speed_recv.sh [far nic]` adds a macvlan on the far port in a network namespace and runs the iperf3 server there at `192.168.1.21`.
  - Without a nic it lists the wired interfaces with their addresses and asks which one.
  - Without the namespace, traffic between two of the PC's own addresses goes over loopback and never reaches the radios.
  - The port itself keeps its address, so the radios' web pages still load while it runs.
  - The namespace has no firewall rules, so iperf3 needs no firewall port opened.
  - On the bench, leave the far port without an address in `192.168.1.0/24`, otherwise the PC may send to `.21` out the far port and miss the radios.
  - It asks for sudo, and Ctrl-C deletes the namespace and the macvlan.
- `speed_send.sh <Mbps|tcp> [seconds]` sends 1500-byte UDP at that rate, or TCP, for 10 s by default.
  - It sends to the address `speed_recv.sh` is serving on, which that script leaves in `$XDG_RUNTIME_DIR/mradio_far_address` while it runs.
  - With the receiver on another machine it sends to `192.168.1.21`, the receiver's default, so neither operator has to pass an address.
  - `--to <receiver ip>` in front sends somewhere else. A receiver given another address prints the `--to` command to use.
  - Options after the seconds go to iperf3, such as `-R` for the far side to send.
  - It refuses a receiver address that belongs to the PC.
  - It stops iperf3 15 s after the test should have ended, since iperf3 otherwise waits forever for the receiver's report once the link drops.
- Read the receiver's lines for UDP, since the sender's only show what it offered.
- TCP acks share the air with the data, so TCP rates sit below the UDP ones.

```sh
./speed_recv.sh
./speed_send.sh 100
./speed_send.sh tcp 30 -R
```

## Bench speed without iperf3

`speed_bench.py` measures the tunnel from one PC by reading the far radio's received counter from its console.

- Plug the PC into the base's port with an address in `192.168.1.0/24`, and plug in the rover's ST-LINK.
- Each rate given in Mbps gets one window of paced 1500-byte UDP to the rover's control port, which drops them without a reply.
  - Every packet is for the rover's MAC, so every one crosses the tunnel.
- The rover's `eth: tunnel` counter over the window gives the received rate, so lost replies cannot skew it.
- `--target` picks another far radio, `--console` its ST-LINK when both are plugged in, and `--seconds` the window length.

```sh
./speed_bench.py 20 40 60 80 100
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
