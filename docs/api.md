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

- read only
- the radio keeps no history
- every count is a uint64 since boot
- each radio reports only itself

| Field                                | Type          | Values                                                             |
| :----------------------------------- | :------------ | :----------------------------------------------------------------- |
| `links.<link>.state`                 | string        | `down`, `associating`, `up`                                        |
| `links.<link>.state_s`               | int           | seconds passed since current state                                 |
| `links.halow.sub_band`               | int           | `low`, `mid`, `high` for the 906, 915, 924 MHz sub-bands           |
| `links.wifi_<band>.channel`          | int           | channel number, band dependent                                     |
| `links.<link>.bw_mhz`                | int           |                                                                    |
| `links.<link>.rtt_ms`                | float or null | for heartbeats, null if none yet                                   |
| `links.<link>.heartbeats_sent`       | int           |                                                                    |
| `links.<link>.heartbeats_acked`      | int           |                                                                    |
| `local.role`                         | string        | `base`, `rover`, changes only on reboot                            |
| `local.ip`                           | string        | IPv4                                                               |
| `local.uptime_ms`                    | int           |                                                                    |
| `local.fw`                           | string        | fw version                                                         |
| `local.links.<link>.rssi_dbm`        | int or null   | the peer's signal                                                  |
| `local.links.<link>.noise_dbm`       | int or null   | the channel's noise floor                                          |
| `local.links.<link>.snr_db`          | int or null   | rssi_dbm minus noise_dbm                                           |
| `local.links.<link>.mcs`             | int or null   | busiest MCS since the last poll, HaLow only                        |
| `local.links.<link>.tx_bytes`        | int           | Ethernet frame bytes handed to the radio, tunnel frames included  |
| `local.links.<link>.rx_bytes`        | int           | Ethernet frame bytes taken from the radio, tunnel frames included |
| `local.links.<link>.tx_packets`      | int or null   | packets sent, a retried one counts once, HaLow counts unicast data |
| `local.links.<link>.tx_failed`       | int or null   | packets not acked after all retries                                |
| `local.links.<link>.tx_pkt_loss_pct` | float or null | tx_failed over tx_packets as a percent, to 0.01, null if none sent |
| `local.links.<link>.tx_status_gap_max_ms` | int or null | longest wait for TX status with 10 frames owed, since boot, HaLow only |
| `local.links.<link>.tx_status_stalls` | int or null | those waits of 200 ms or more since boot, HaLow only |
| `local.system.mcu_temp_c`            | int or null   | MCU die temperature in °C, null if the ADC failed to start         |
| `local.system.heap_free`             | int           | bytes free in the FreeRTOS heap, which malloc and new share        |
| `local.system.heap_min`              | int           | bytes, lowest since boot to show max usage                         |
| `local.system.cm7_load_pct`          | int or null   | percent of the last second the CM7 was busy, null until then       |
| `local.system.cm4_load_pct`          | int           | percent of the last second the CM4 was busy                        |
| `local.system.eth`                   | string        | `down`, `10H`, `10F`, `100H`, `100F`, detects bad hardware         |
| `local.system.reset_reason`          | string        | `power_on`, `brownout`, `watchdog`, `software`, `pin`, `unknown`   |
| `local.system.tx_ring_size.<pri>`    | int           | queued slots in CM4 -> CM7 ring per priority (`low`, `medium`, `high`) |
| `local.system.rx_ring_size.<pri>`    | int           | queued slots in CM7 -> CM4 ring per priority (`low`, `medium`, `high`) |
| `local.system.tx_ring_dropped.<pri>` | int           | CM4 -> CM7 ring drops per priority (`low`, `medium`, `high`)           |
| `local.system.rx_ring_dropped.<pri>` | int           | CM7 -> CM4 ring drops per priority (`low`, `medium`, `high`)           |

## Config

| Field                       | Type        | Values                  |
| :-------------------------- | :---------- | :---------------------- |
| `role`                      | string      | `base`, `rover`         |
| `net.ip`                    | string      | IPv4                    |
| `net.mask`                  | string      | IPv4, /8 to /30         |
| `halow.sub_band`            | int         | `low`, `mid`, `high`    |
| `halow.bw_mhz`              | int         | 1, 2, 4, 8              |
| `halow.tx_power_dbm`        | int         | 0 to 30                 |
| `wifi_2_4.channel`          | int         | 1 to 11                 |
| `wifi_2_4.bw_mhz`           | int         | 20, 40                  |
| `wifi_2_4.tx_power_dbm`     | int         | 0 to 30                 |
| `wifi_5.channel`            | int         | US channels             |
| `wifi_5.bw_mhz`             | int         | 20, 40, 80              |
| `wifi_5.tx_power_dbm`       | int         | 0 to 24 or 0 to 30      |
| `wifi_band`                 | string      | `5`, `2.4`              |
| `port_rules`                | array       | up to 16 rules          |
| `port_rules.<n>.priority`   | string      | `low`, `medium`, `high` |
| `port_rules.<n>.link`       | string      | `halow`, `wifi`         |
| `port_rules.<n>.port_begin` | int         | 1 to 65535              |
| `port_rules.<n>.port_end`   | int         | `port_begin` to 65535   |

- `wifi_band` picks the band Wi-Fi runs on, `5` by default, since the chip runs one band at a time
- each port rule gives every port from `port_begin` to `port_end` its priority and link
  - a port in several ranges takes the highest of their priorities, and `halow` if any of them names it
  - a link never fails over, so while it is down its traffic is dropped
  - the rules match the destination port of UDP over IPv4, and a datagram whose port is in no range is `low` over `wifi`
  - all other traffic is `high` over `halow`
  - a patch with `port_rules` replaces the whole list, and every rule needs all four fields
  - each radio orders the traffic entering its port and the traffic leaving through it by its own rules

## ConfigPatch

Any subset* of config

*see error handling below

| Fields                                      | Applied to      | Takes effect   |
| :------------------------------------------ | :-------------- | :------------- |
| `role`, `net`                               | this radio only | on next reboot |
| `halow.sub_band`, `halow.bw_mhz`            | both radios     | immediately    |
| `wifi_<band>.channel`, `wifi_<band>.bw_mhz` | both radios     | immediately    |
| `wifi_band`                                 | both radios     | immediately    |
| `halow.tx_power_dbm`                        | this radio only | immediately    |
| `wifi_<band>.tx_power_dbm`                  | this radio only | immediately    |
| `port_rules`                                | this radio only | immediately    |

- both radios must share a frequency and width for a link to come up, so those fields are synced
- `port_rules` are not synced, so set them on both radios for both directions to use the same link
- the sync goes to the peer over UDP port 5002 on every link that is up, and only radio links accept it
- `base` should run access points, `rover` the stations
- both links use a passphrase built into the firmware, HaLow with SAE and Wi-Fi with WPA2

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

| Status | `error`                                                                                            |
| :----- | :------------------------------------------------------------------------------------------------- |
| 400    | `bad_json`, `unknown_field`, `missing_field`, `bad_type`, `out_of_range`, `multiple_links_changed` |
| 404    | `not_found`                                                                                        |
| 409    | `other_link_down`                                                                                  |
| 413    | `too_large`                                                                                        |
| 415    | `unsupported_media_type`                                                                           |
| 500    | `internal`                                                                                         |
| 502    | `peer_unreachable`                                                                                 |
| 503    | `busy`                                                                                             |
