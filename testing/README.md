# Link test harness

`harness.py` flashes a board with the link test, which runs on HaLow and Wi-Fi at the same time, logs every plugged-in ST-LINK console and a USB GPS with a host timestamp, shows a live dashboard, and writes a report at the end.

- The firmware side is `CM7/Core/Src/link_test.cpp`, built in with `-DLINK_TEST=ON`.
  - Every second each board prints one line per radio, such as `link test halow ap:` and `link test wifi_5 ap:`.
  - The line has tx and rx throughput, flood packets and loss, ping replies and RTT, and on the STA its RSSI. HaLow lines also carry the busiest MCS.
  - Every line ends with the board's CPU load over the window.
  - The base also sends each of its lines to the rover over every radio link that is up, on UDP port 5003.
    - The rover prints them with a `peer ` prefix, so its console alone carries both ends.
    - When the base's own console is plugged in too, the harness keeps its lines and drops the relayed copies.
    - While every link is down nothing arrives from the base, and the rover's own lines show the outage.
- One board floods UDP at the other on port 5001 over each radio at once. By default the STA floods and the AP receives, since video flows rover to base.
- Wi-Fi tx counts frames the driver queued.
  - Its queue holds 16 frames. A frame past that is refused, counted in `err`, and the flood sleeps 1 ms before the next.
  - Read Wi-Fi throughput and loss at the receiver all the same, since a queued frame can still be lost over the air.
- Wi-Fi pings come from its 1 s heartbeat, since the HaLow windows hold the one mmping session.
  - An unpaced Wi-Fi flood keeps the driver's queue full, so many heartbeats are refused and the link can read down.
- HaLow outranks Wi-Fi on the board, so a Wi-Fi flood takes what HaLow leaves.
  - The HaLow driver tasks run above lwIP and the Wi-Fi driver, and HaLow's SPI interrupts above the Wi-Fi SDIO interrupt.
  - The Wi-Fi driver takes its buffers from the heap, so it cannot drain lwIP's packet pool.

## Commands

| Command | Action |
| :-- | :-- |
| `./flash_ap.sh` | Build the AP link test and flash it to the first ST-LINK |
| `./flash_sta.sh` | Build the STA link test and flash it to the first ST-LINK |
| `./harness.py` | Ask for a test name and a length, open the live dashboard, then capture |
| `./harness.py --name "site 1" --minutes 30` | Capture without the questions |
| `./harness.py report results/<run>` | Rebuild the report of a past run |
| `python3 test_harness.py` | Check the parser, the stop table and the report |
| `./clear_results.sh` | List every run in `results/` and delete them after a yes, `-y` skips the question |

- The capture length defaults to 1 minute, and Ctrl-C ends it early. `--reset` resets the local boards first, and `--no-open` only prints the dashboard link.
- The report is written when the capture ends, and its `file://` link is printed.

## Dashboard

The harness serves the dashboard at `http://127.0.0.1:8765/`, or another free port when that one is taken, and opens it in the default browser.

- Each radio has a tile with a large state block.
  - It is green while a ping or flood packet got through in the last 3 s, and red otherwise.
  - A link down line from the car turns it red at once.
  - It goes grey when no window has arrived for 3 s, so a dead feed cannot pass for a good link.
  - The table under it shows tx, rx, flood loss, pings, RTT, RSSI and MCS for the base and the car from the newest window.
- The strip at the top shows the distance from the base, the GPS fix and satellites, the last mark and the run time.
- The buttons write into the run.
  - Set base takes the current GPS fix as the base. It stays disabled until there is a fix.
  - Stop marks `stop 1`, `stop 2` and so on, and Drive marks the segment between stops.
  - Enter in the terminal still marks a stop, and a typed label then Enter marks that label.
- Two charts plot RSSI at the car and flood loss against distance once the base is set.
- A page opened partway through replays about the last 15 minutes.

## GPS

Any USB u-blox 7 or 8 receiver works, such as one built on the UBX-G7020KT.

- Linux sees it as a USB serial device sending NMEA once a second, so it needs no driver, u-center or gpsd.
- The harness picks the first `/dev/serial/by-id/usb-u-blox*` and logs only its GGA sentences, which carry the position, fix quality and satellites.
- Without one the capture runs as before and distance stays blank.
- Mount it on the roof next to the rover radio. A cold fix takes about 30 s under open sky.

`flash_ap.sh` and `flash_sta.sh` pass any options on to `harness.py flash`, which writes both cores.

- CM4 runs the Ethernet port, so it is built into `fw/mradio/build/cm4` and flashed with every link test.

- `--index 1` picks the second ST-LINK when both boards are plugged in.
- `--sub-band low|mid|high` and `--bw 1|2|4|8`, default mid at 8 MHz. Both boards need the same values.
- `--tx-power` caps the power in dBm. 0, the default, leaves it at the regulatory limit.
  - On the bench a few dBm is plenty. At full power the receiver saturates, RSSI reads 0 and the rate drops.
  - Two boards flooding at full power tripped the bench supply's current limit once, and flooding both radios tripped it again. Wi-Fi power is not capped by `--tx-power`.
- `--flood` or `--no-flood` overrides which side floods.
- `--rate` paces the HaLow flood and `--wifi-rate` the Wi-Fi flood, both in kbps. 0 floods as fast as the link takes it.
- Every build compiles morselib at `-O2`. At `-Os`, the normal firmware's level, the receiver comes up in a slow mode of about 4 Mbps on most boots.
- Each build goes to `fw/mradio/build/link_test_<role>`, with the settings it flashed in `link_test.json`. Captures on the same PC copy those settings into the report header.

## In the field

1. Flash both boards the night before, with the same sub-band and width.
2. Plug the rover's ST-LINK and the GPS into the car laptop. The base needs only power.
3. Park next to the base, run `./harness.py`, and give the run a name and a length.
4. Wait for the dashboard to show a fix with 6 or more satellites, then press Set base.
5. Press Stop on arriving at a stop and Drive when leaving, so the drive between stops is its own segment.

- The base's lines reach the car over the radios, so one laptop records loss and received throughput at both ends.

## Output

Each run is a folder under `results/` named by start time and test name.

- `capture.log` is every console line, GPS GGA sentence, base point and stop mark, prefixed with Unix time and its source.
- `meta.json` has the start time, the test name and the last flash settings from this PC.
- `windows.csv` is one row per window, with the stop it fell in, whether it came over the relay, and its distance from the base.
  - A window takes its distance from a GPS fix within 1.5 s of it.
- `report.html` has the stop table, one set of charts per radio with the stop marks and link drops, a distance chart, the event list and every window.

## Tunnel throughput

`tunnel_rate.py` measures the Ethernet tunnel with the normal firmware, not the link test.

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
  - The next four bytes are the HaLow MCS, bandwidth in MHz, guard interval and traveling pilots, each `0xFF` for unset.
  - A guard interval of 0 is short and 1 is long, and traveling pilots of 0 turns them off.
- The link test applies the rate within a window and prints a `knobs:` line. A value survives a reset, so it also covers the next association.
- For example, this pins MCS5 at 8 MHz with a short guard interval.

```sh
STM32_Programmer_CLI -c port=SWD sn=<serial> mode=HOTPLUG -w32 0x3800FFF8 0x4B4E4F42 0xFF000805
```

- Writing `0xFFFFFFFF` as the second word, or a power cycle, returns to normal rate control.
- Each HaLow window is followed by a `link test pause:` line, which counts the TX pauses from the host packet pool, the chip and every other source, with the time each held TX paused.
