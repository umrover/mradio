# Flash and RAM layout

From `arm-none-eabi-size -A` built with Release

| Region                 | Address      | Size    | Used by                                      |
| ---------------------- | ------------ | ------- | -------------------------------------------- |
| Bank 1, sectors 0 to 7 | `0x08000000` | 1024 KB | CM7 image, `stm32h745xx_flash_CM7.ld`        |
| Bank 2, sector 0       | `0x08100000` | 128 KB  | CM4 image, `CM4/flash_limit.ld`              |
| Bank 2, sectors 1 to 6 | `0x08120000` | 768 KB  | CM7 Wi-Fi driver and firmware, `CM7/wifi.ld` |
| Bank 2, sector 7       | `0x081E0000` | 128 KB  | Saved config, `storage.cpp`                  |

| Region          | Address      | Size   | Used by                                                         | Cache                           |
| --------------- | ------------ | ------ | --------------------------------------------------------------- | ------------------------------- |
| ITCM            | `0x00000000` | 64 KB  | Unused                                                          | Not cached                      |
| DTCM            | `0x20000000` | 128 KB | The first heap region                                           | Not cached                      |
| AXI SRAM        | `0x24000000` | 512 KB | CM7 data, then the second heap region up to the main stack      | D-cache                         |
| SRAM1 and SRAM2 | `0x10000000` | 256 KB | CM4 data, heaps and stacks                                      | CM4 has no cache                |
| SRAM3           | `0x30040000` | 32 KB  | CM4 Ethernet DMA, `CM4/eth.ld`                                  | CM4 has no cache                |
| SRAM4           | `0x38000000` | 64 KB  | Frames between the cores and the debug knobs, `Common/sram4.ld` | Uncached on CM7 by MPU region 1 |
| Backup SRAM     | `0x38800000` | 4 KB   | Unused                                                          |                                 |

## Ethernet across the cores

- CM4 owns the Ethernet MAC and PHY, and CM7 keeps lwIP, so Ethernet is one more netif on CM7.
- Frames cross in two rings in SRAM4, one for each direction, with 16 slots of 1536 bytes each.
  - The names follow Nate's `ethernet_dev` code. `tx_ring_buf` carries frames from Ethernet toward the radios and `rx_ring_buf` carries them back, both in `Common/Inc/RingBuffer.hpp`.
  - CM4's side is `EthDriver` and `mradio.cpp`, where `handleEthRx` fills `tx_ring_buf` and `checkRxBuf` empties `rx_ring_buf`.
  - A writer fills a slot in place between `reserve` and `push`, and a reader uses it in place between `front` and `pop`, so each frame is copied once on each side.
  - Each ring has one producer core and one consumer core, so ordered loads and stores of the indices are enough.
  - The producer releases a hardware semaphore after a push, which interrupts the other core. HSEM 1 wakes CM7 and HSEM 2 wakes CM4, and HSEM 0 stays the boot handshake.
- CM7 clears the block and writes the MAC address into it before it releases CM4 at boot.
  - SRAM4 keeps its contents across a reset, so a stale ring would otherwise survive.
  - CM4 bus faults on reads of the unique ID at `0x1FF1E800`, so it cannot derive the address itself.
- CM4 publishes the port state in the block, which CM7 reads for `local.system.eth` and the netif link.

## CM7 heap

- One heap_5 heap serves FreeRTOS, malloc, lwIP, WHD and morselib.
  - Its first region is all of DTCM, and its second is the AXI SRAM between the end of `.bss` and the main stack.
  - `CM7/mradio_CM7.ld` sizes both, and `heap_regions.cpp` hands them to FreeRTOS, so the AXI region follows the statics as code changes.
  - Together they come to about 564 KB in the link test build, where the old fixed heap was 256 KB.
- heap_5 hands out the lowest free address that fits, so the task stacks and kernel objects made at boot fill DTCM, which has no cache and no wait states.
  - With DTCM in the heap HaLow ran about 1 Mbps faster than with AXI SRAM alone, in 2 associations against 3.
  - The station peaked at about 240 KB in use with both floods running, so the AXI region alone would also fit.
- DMA1 and SDMMC1 cannot reach DTCM, so the radio drivers never DMA from a caller's buffer there.
  - The HaLow SPI driver copies every transfer through its own buffer in AXI SRAM.
  - The SDIO driver copies any buffer outside AXI SRAM through its own buffer.

## Debug knobs

- `debug_knobs.cpp` keeps an 8-byte block in the last 8 bytes of SRAM4, at `0x3800FFF8`, which a debugger can write while the firmware runs.
  - MPU region 1 leaves SRAM4 uncached on CM7, so the CPU sees a write at once.
  - The block is never zeroed, so a value survives a reset, and a magic word guards against power-on garbage.
- The link test applies the HaLow rate override once a window, and morselib asks the block before it sends with traveling pilots.
