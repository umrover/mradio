# Radio HTTP API

Base URL `http://<radio-ip>/api`

| Method | Path      | Request body | Success      |
| :----- | :-------- | :----------- | :----------- |
| GET    | `/status` | none         | `200` Status |
| GET    | `/config` | none         | `200` Config |
| POST   | `/config` | see below    | `200` Config |
| POST   | `/reboot` | none         | `200` Ok     |

- every POST must send `Content-Type: application/json`, which keeps other sites in the operator's browser from posting

## Status

`<link>` is `halow`, `wifi_2_4` or `wifi_5`.

- read only, this is how the basestation gets telemetry
- the radio keeps no history, so it reports running counts and the basestation computes rates from the change between polls
- every count is a uint64 since boot
- each radio reports only itself, so the basestation polls both radios
- should be totally achievable my firmware

| Field                             | Type          | Values                                                       |
| :-------------------------------- | :------------ | :----------------------------------------------------------- |
| `links.<link>.state`              | string        | `down`, `associating`, `up`                                  |
| `links.<link>.state_s`            | int           | seconds passed since current state                           |
| `links.halow.sub_band`            | string        | `low`, `mid`, `high`                                         |
| `links.wifi_<band>.channel`       | int           | channel number, band dependent                               |
| `links.<link>.bw_mhz`             | int           |                                                              |
| `links.<link>.rtt_ms`             | float or null | for heartbeats, null if none yet                             |
| `links.<link>.heartbeats_sent`    | int           |                                                              |
| `links.<link>.heartbeats_acked`   | int           |                                                              |
| `local.role`                      | string        | `base`, `rover`, changes only on reboot                      |
| `local.ip`                        | string        | IPv4                                                         |
| `local.uptime_ms`                 | int           |                                                              |
| `local.fw`                        | string        | fw version                                                   |
| `local.links.<link>.rssi_dbm`     | int or null   | the peer's signal                                            |
| `local.links.<link>.noise_dbm`    | int or null   | the channel's noise floor                                    |
| `local.links.<link>.snr_db`       | int or null   | rssi_dbm minus noise_dbm                                     |
| `local.links.<link>.mcs`          | int or null   | busiest MCS since the last poll, HaLow only                  |
| `local.links.<link>.tx_bytes`     | int           | IP bytes handed to the radio                                 |
| `local.links.<link>.rx_bytes`     | int           | IP bytes taken from the radio                                |
| `local.links.<link>.tx_packets`   | int or null   | packets sent, HaLow counts each retry as another             |
| `local.links.<link>.tx_failed`    | int or null   | packets not acked after all retries, HaLow counts each unacked try |
| `local.links.<link>.tx_pkt_loss_pct` | float or null | tx_failed over tx_packets as a percent, to 0.01, null if none sent |
| `local.system.mcu_temp_c`         | int or null   | MCU die temperature in °C, null if the ADC failed to start   |
| `local.system.heap_free`          | int           | bytes free in the FreeRTOS heap, which malloc and new share  |
| `local.system.heap_min`           | int           | bytes, lowest since boot to show max usage                   |
| `local.system.cm7_load_pct`       | int or null   | percent of the last second the CM7 was busy, null until then |
| `local.system.cm4_load_pct`       | null          | null until the CM4 reports its load                          |
| `local.system.eth`                | string        | `down`, `10H`, `10F`, `100H`, `100F`, detects bad hardware   |
| `local.system.reset_reason`       | string        | `power_on`, `brownout`, `watchdog`, `software`, `pin`, `unknown` |

## Config

| Field                   | Type        | Values                |
| :---------------------- | :---------- | :-------------------- |
| `role`                  | string      | `base`, `rover`       |
| `net.ip`                | string      | IPv4                  |
| `net.mask`              | string      | IPv4, /8 to /30       |
| `link.passphrase_set`   | bool        | read only             |
| `halow.sub_band`        | string      | `low`, `mid`, `high`  |
| `halow.bw_mhz`          | int         | 1, 2, 4, 8            |
| `halow.tx_power_dbm`    | int         | 0 to 30               |
| `halow.mcs`             | int or null | 0 to 7, null for auto |
| `wifi_2_4.channel`      | int         | 1 to 11               |
| `wifi_2_4.bw_mhz`       | int         | 20, 40                |
| `wifi_2_4.tx_power_dbm` | int         | 0 to 30               |
| `wifi_5.channel`        | int         | US channels           |
| `wifi_5.bw_mhz`         | int         | 20, 40, 80            |
| `wifi_5.tx_power_dbm`   | int         | 0 to 24 or 0 to 30    |
| `port_rules`            | array       | up to 16 rules        |
| `port_rules.<n>.priority` | string    | `low`, `medium`, `high` |
| `port_rules.<n>.port_begin` | int     | 1 to 65535            |
| `port_rules.<n>.port_end` | int       | `port_begin` to 65535 |

- each port rule gives every port from `port_begin` to `port_end` its priority
  - a port in several ranges takes the highest of their priorities
  - a port in no range is `low`
  - a patch with `port_rules` replaces the whole list, and every rule needs all three fields
  - the rules are saved but nothing classifies traffic by them yet
- channel 165 has no 40 or 80 MHz partner, so it only takes 20 MHz
- transmit power is conducted and capped at the FCC limit, 30 dBm under 15.247, and 24 dBm on 5 GHz channels 36 to 144 under 15.407
- `halow.sub_band` is the competition sub-band, `low` 902 to 910, `mid` 911 to 919, `high` 920 to 928 MHz
- the channel is centered in the sub-band at 906, 915 or 924 MHz, except `low` at 8 MHz
- narrower widths trade throughput for range and leave more margin inside the sub-band edges
- `low` at 8 MHz sits at 906.5 MHz and spans 902.5 to 910.5, 0.5 MHz past the sub-band edge, since the MM6108 firmware rejects 8 MHz at 906 MHz, see `web_config_notes.md` 1.1

## ConfigPatch

Any subset* of config, as well as:

`link.passphrase`, 8 to 63 chars

*see error handling below

| Fields                                      | Applied to      | Takes effect   |
| :------------------------------------------ | :-------------- | :------------- |
| `role`, `net`                               | this radio only | on next reboot |
| `link`                                      | both radios     | on next reboot |
| `halow.sub_band`, `halow.bw_mhz`            | both radios     | immediately    |
| `wifi_<band>.channel`, `wifi_<band>.bw_mhz` | both radios     | immediately    |
| `halow.tx_power_dbm`, `halow.mcs`           | this radio only | immediately    |
| `wifi_<band>.tx_power_dbm`                  | this radio only | immediately    |
| `port_rules`                                | this radio only | immediately    |

- both radios must share a frequency and width for a link to come up, so those fields are synced
- the sync goes to the peer over UDP port 5002 on every link that is up, and only radio links accept it
- the base also resends its shared fields every 10 s, so the rover converges on them after a sync whose ack was lost
- `base` runs the HaLow and Wi-Fi access points and `rover` the stations
- the IF573 runs one band at a time, 5 GHz, so `wifi_2_4` is stored and synced but not run
- a fresh board takes its role, HaLow band, width and power cap from the build, and `harness.py flash` erases the saved config
- transmit power and MCS is scoped only to the local radio
- to change the other radio's own fields, send the request to its Ethernet IP

### Error Handling

- a field sent with its current value is not a change, and none of these rules apply to it
- reject `net` values that are invalid with `400 out_of_range`
- if it's a both radio change, and the peer is unreachable, reject with `502 peer_unreachable`
  - the peer may still have taken the change, and within 10 s the rover follows whatever the base holds
- a link's shared fields change only while another link is up, otherwise `409 other_link_down`
  - a failed retune on the only working link would leave the radios unable to reach each other
- do not allow changes to the shared fields of more than one link at a time, reject with `400 multiple_links_changed`

## Ok

sample:

```json
{ "ok": true }
```

## Error

`field` is the path of the offending option, or null

sample:

```json
{
  "error": "out_of_range",
  "field": "halow.bw_mhz",
  "reason": "expected 1, 2, 4 or 8"
}
```

Error table

| Status | `error`                                                                           |
| :----- | :-------------------------------------------------------------------------------- |
| 400    | `bad_json`, `unknown_field`, `missing_field`, `bad_type`, `out_of_range`, `multiple_links_changed` |
| 404    | `not_found`                                                                       |
| 409    | `other_link_down`                                                                 |
| 413    | `too_large`                                                                       |
| 415    | `unsupported_media_type`                                                          |
| 500    | `internal`                                                                        |
| 502    | `peer_unreachable`                                                                |
| 503    | `busy`                                                                            |
