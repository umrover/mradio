# airoc

part of [AIROC-Wi-Fi-Bluetooth-STM32](https://github.com/Infineon/AIROC-Wi-Fi-Bluetooth-STM32) `release-v1.8.0`

trimmed, uses lwIP and FreeRTOS from morselib

## Changes

- `cy_network_mw_core.c` skips `tcpip_init`
- `cy_network_mw_core.c` and `cy_nw_helper.c` take `LOCK_TCPIP_CORE` around raw lwIP calls
- `wifi_bt_if.c` includes the HAL UART and LPTIM headers only when those HALs are enabled
- `stm32_cyhal_sdio_irq_handler` treats data and command timeouts as errors
- `whd_bus_sdio_send_buffer` no longer sends 4 bytes past each packet
- `AC_QUEUE_SIZE` in `whd_sdpcm.c` can be set from the build
