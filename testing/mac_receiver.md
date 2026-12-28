# Mac as the far-end receiver

The Mac only runs an iperf3 server. It does not need this repo.

## Before the trip, with internet

Install [Homebrew](https://brew.sh), then:

```sh
brew install iperf3
```

## At the site, on the Mac

1. Cable the Mac to the far radio.
2. Find the Ethernet adapter's device name, such as `en5`:

   ```sh
   networksetup -listallhardwareports
   ```

3. Set the address, with your device name in place of `en5`. Repeat this after a replug or reboot.

   ```sh
   sudo ifconfig en5 inet 10.1.0.21 netmask 255.255.255.0
   ```

4. Start the receiver and leave it running. Allow incoming connections if macOS asks, and keep the lid open.

   ```sh
   caffeinate -i iperf3 -s
   ```

## On the Linux laptop

Cable it to the near radio, with an address on `10.1.0.0/24` other than `.6`, `.7` or `.21`. Then, from `testing/`:

```sh
ping 10.1.0.21
./iperf3_send.sh --udp 5
./iperf3_send.sh --tcp
```

Add `10 -R` to the end of a send command to test from the Mac to the laptop.
