# airoc

part of [AIROC-Wi-Fi-Bluetooth-STM32](https://github.com/Infineon/AIROC-Wi-Fi-Bluetooth-STM32) `release-v1.8.0`

trimmed, uses lwIP and FreeRTOS from morselib

## Changes

- `cy_network_mw_core.c`
  - skips `tcpip_init`, since `mmipal_init` already started lwIP under the HaLow netif
  - takes `LOCK_TCPIP_CORE` around raw lwIP calls
  - `wifioutput` copies each frame through `cy_wifi_tx_frame_copy` and returns `ERR_MEM` when the copy is refused or WHD's queue is full, so senders back off instead of spinning
  - `cy_network_ping` sends at IP TOS 0xC0, DSCP 48, which WHD queues and sends at WMM priority 7
    - lwIP's echo reply keeps the request's IP header, so the peer's reply goes at priority 7 as well
    - the tunnel's frames carry no IP header, so they stay best effort and queue behind the heartbeats
- `cy_nw_helper.c` and `cy_lwip_dhcp_server.c` take `LOCK_TCPIP_CORE` around raw lwIP calls
- `cy_network_buffer_lwip.c`
  - TX buffers come from the heap rather than lwIP's pool, since an ioctl waits forever for a buffer and Wi-Fi must not drain the pool HaLow uses
  - `cy_wifi_tx_frame_copy` holds at most 24 frames at once and marks the ones it counts, so a Wi-Fi flood cannot take the heap morselib needs
  - `cy_wifi_tx_frames_held` reports that count for the Ethernet tunnel
  - `cy_wifi_tx_frame_released` is a weak hook called as each counted frame is freed, which the tunnel uses to refill the queue at once
  - `cy_buffer_set_size` refuses to grow a pbuf or resize a chain
- `wifi_bt_if.c` includes the HAL UART and LPTIM headers only when those HALs are enabled
- `stm32_cyhal_sdio.c`
  - SDIO errors and timeouts reach WHD instead of being cleared in the ISR and returned as success
  - the ISR handles command and data flags only during a CMD53, so it no longer steals CMDREND from a polled CMD52
  - outside a CMD53 the ISR clears any CMD53 flag still unmasked, since one landing before the thread masks it re-entered forever
  - function 2 transfers are not retried, since a replayed read of the F2 FIFO returns the next bytes
  - read cache maintenance covers exactly the DMA length instead of one line past the buffer
  - the bounce buffer must be a whole number of 64-byte blocks, since a read DMAs whole blocks
  - a buffer outside AXI SRAM goes through the bounce buffer, since SDMMC1's DMA cannot reach DTCM, where part of the heap lives
  - the card interrupt stays masked from the ISR until WHD re-arms it before sleeping
  - thread-side `MASK` updates run in a critical section
  - `SDMMC_R5_ERROR` is bit 11, as in the SDIO spec
  - a failed CMD53 is followed by an SDIO abort sent with CMDSTOP
    - a data CRC error on a multi-block read left the DPSM waiting out a timeout of 0xFFFFFFFF clocks, which every retry restarted
    - the card stayed mid transfer too, so every later CMD53 failed until a reset
  - counts CMD53 failures since the last success, which the Wi-Fi monitor uses to reset the MCU once the bus has failed for 30 s
- `whd_allow_wlan_bus_to_sleep` keeps the bus awake, since waking the chip through KSO sometimes failed every retry until a reset
- `whd_bus_sdio_wait_for_wlan_event` re-arms the card interrupt
- `whd_bus_sdio_send_buffer` no longer sends 4 bytes past each packet
- the WHD thread polls for frames every 100 ms when idle, since frames queued after a failed SDIO read raised no new interrupt and sat for minutes
- `whd_cdc_bdc.c`
  - drops frames and events whose interface index is out of range or unset
  - `whd_cdc_send_ioctl` gives `ioctl_mutex` back on every exit, where an early error left every later ioctl waiting forever
  - `whd_cdc_send_ioctl` frees the request on every exit before it reaches the bus, where each early error leaked a buffer
- `whd_wifi_api.c`
  - `whd_wifi_get_iovar_buffer` counts the iovar name inside the 1500-byte limit, where a 1536-byte request such as `counters` never sent and leaked 1548 bytes each try
  - `whd_wifi_get_iovar_buffer` copies no further than the reply reaches and zeroes the rest
  - `whd_wifi_switch_ap_chanspec` moves a running AP to a new chanspec, width included, after announcing it in beacons
  - a join is accepted without a probe response event, which an AP found by its beacon never sends, where it tore the connection down after 3 s
  - a join ends as soon as the chip reports it failed, where it waited out the full 13 s
- `whd_ap.c` keeps a channel width the caller set instead of forcing 20 MHz
- `whd_sdpcm.c`
  - `AC_QUEUE_SIZE` can be set from the build and is now the real limit, not one more
  - the send queue mutex is released on the empty-queue error path
- `cy_wcm.c`
  - treats an AP-only interface as usable, since it is WHD's primary one
  - retries a lost join every second, where it backed off to 32 s
  - rejoins after a deauth, a disassoc or any other link loss, where only a beacon loss used to rejoin and the rest left the station down until the application reconnected
  - runs timed rejoins on the WCM worker instead of the FreeRTOS timer task
    - a rejoin blocks for seconds, and HaLow starts a timer per packet, so the timer queue filled and the next retry was lost for good
  - ends its rejoin chain once the application disconnects, where it kept joining an empty SSID beside mradio's own join
  - zeroes the AP it rejoins by BSSID, so the join scans every channel
    - only the security, SSID and BSSID were set, leaving channel, band and BSS type as stack garbage
    - mradio never sets a BSSID, so this branch never runs here
  - never hears of an AP that goes quiet, since WHD turns on firmware roaming and the chip sends no link down, so mradio's Wi-Fi monitor rejoins after 10 s without heartbeat replies
- `cy_wcm.h` adds a full `chanspec` to the AP config, which overrides band and channel when nonzero
- `wifi.cmake`
  - defines `CY_DISABLE_XMC7000_DATA_CACHE`, as the vendor default intends
  - sets `AC_QUEUE_SIZE` to 16 frames, down from 64, so a stalled queue holds less heap
  - runs the WHD thread at priority 2, below morselib and lwIP, so HaLow gets the CPU first
  - sets the SDIO interrupt to priority 6, one below HaLow's SPI, DMA and shared EXTI, so HaLow interrupts preempt it

## Heap leak found 2026-12-01

- The station leaked about 1.5 KB a second whenever its Wi-Fi link was up, which wedged HaLow within a few minutes of a flood.
- `WifiRadio::sample_tx_stats` asks WCM's `cy_wcm_get_wlan_statistics` for the `counters` iovar once a second, with a 1536-byte buffer.
  - `whd_wifi_get_iovar_buffer` capped the data at 1500 bytes but forgot the 12-byte name, so the request was 1512 bytes, over `WHD_IOCTL_MAX_TX_PKT_LEN`.
  - `whd_cdc_send_ioctl` rejected it before it reached the bus and returned without freeing the 1548-byte request.
- The station's Wi-Fi `tx_packets` and `tx_failed` were empty until this fix, since the query never succeeded.
