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
caffeinate -i python3 logger.py --name mac --share-gps --far-poll-hz 0.1 --web
```

Answer `g` for the GPS port, then open `http://localhost:8080`. Marks saved on either laptop show up on both.

## Linux laptop, at the rover radio

```sh
python3 logger.py --name linux --near rover --base-gps 10.1.0.21 --web
```

Open `http://localhost:8080`. The base position comes from the Mac's GPS. At each stop, in a second terminal:

```sh
./iperf3_send.sh --udp 5 60 --get-server-output | tee -a runs/iperf.log
```

## Afterwards

```sh
python3 range_report.py runs/<file>-linux.jsonl
```
