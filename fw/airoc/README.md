# airoc

part of [AIROC-Wi-Fi-Bluetooth-STM32](https://github.com/Infineon/AIROC-Wi-Fi-Bluetooth-STM32) `release-v1.8.0`

trimmed, uses lwIP and FreeRTOS from morselib

## Changes

- `cy_network_mw_core.c` skips `tcpip_init`
- `cy_network_mw_core.c` and `cy_nw_helper.c` take `LOCK_TCPIP_CORE` around raw lwIP calls
- `wifi_bt_if.c` includes the HAL UART and LPTIM headers only when those HALs are enabled
- `stm32_cyhal_sdio.c`
  - SDIO errors and timeouts reach WHD instead of being cleared in the ISR and returned as success
  - the ISR handles command and data flags only during a CMD53, so it no longer steals CMDREND from a polled CMD52
  - function 2 transfers are not retried, since a replayed read of the F2 FIFO returns the next bytes
  - read cache maintenance covers exactly the DMA length instead of one line past the buffer
  - the card interrupt stays masked from the ISR until WHD re-arms it before sleeping
  - thread-side `MASK` updates run in a critical section
  - `SDMMC_R5_ERROR` is bit 11, as in the SDIO spec
- `whd_bus_sdio_wait_for_wlan_event` re-arms the card interrupt
- `whd_bus_sdio_send_buffer` no longer sends 4 bytes past each packet
- `whd_cdc_bdc.c` drops frames and events whose interface index is out of range or unset
- `whd_sdpcm.c`
  - `AC_QUEUE_SIZE` can be set from the build and is now the real limit, not one more
  - the send queue mutex is released on the empty-queue error path
- `cy_buffer_set_size` refuses to grow a pbuf or resize a chain
- `wifi.cmake` defines `CY_DISABLE_XMC7000_DATA_CACHE`, as the vendor default intends
