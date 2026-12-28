# Two-laptop range test

## Setup, with internet

Clone the repo on the Mac, then run `./setup.sh` in `testing/` on both laptops.

## Mac, at the base radio

Find the Ethernet adapter with `networksetup -listallhardwareports` and use its name in place of `en5`.

```sh
sudo ifconfig en5 inet 10.1.0.21 netmask 255.255.255.0
caffeinate -i iperf3 -s
```

In a second terminal:

```sh
caffeinate -i python3 logger.py --name mac --near base --far-poll-hz 0.1
```

## Linux laptop, at the rover radio

```sh
python3 logger.py --name linux --near rover --web
```

Open `http://localhost:8080` and set the base position while parked at the base. At each stop, in a second terminal:

```sh
./iperf3_send.sh --udp 5 60
```

## Afterwards

Copy the Mac's `runs/` log to the Linux laptop, then:

```sh
python3 range_report.py runs/<file>-linux.jsonl
```
