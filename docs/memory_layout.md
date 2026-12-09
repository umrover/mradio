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
| AXI SRAM        | `0x24000000` | 256 KB | CM7 data, then the second heap region                           | D-cache                         |
| AXI SRAM        | `0x24040000` | 160 KB | Frames between the cores, `Common/eth_bridge.ld`                | Write-through on CM7, MPU regions 2 and 3 |
| AXI SRAM        | `0x24068000` | 96 KB  | The third heap region, then the main stack                      | D-cache                         |
| SRAM1 and SRAM2 | `0x10000000` | 256 KB | CM4 data, heaps and stacks                                      | CM4 has no cache                |
| SRAM3           | `0x30040000` | 32 KB  | CM4 Ethernet DMA descriptors and receive buffers, `CM4/eth.ld`  | CM4 has no cache                |
| SRAM4           | `0x38000000` | 64 KB  | The debug knobs, `Common/sram4.ld`                              | Uncached on CM7 by MPU region 1 |
| Backup SRAM     | `0x38800000` | 4 KB   | Unused                                                          |                                 |

## Ethernet across the cores

- CM4 owns the Ethernet MAC and PHY, and CM7 keeps lwIP and the tunnel, see `ethernet.md`.
- Frames cross in six rings in AXI SRAM, one per priority in each direction, with slots of 1536 bytes.
  - The names follow Nate's `ethernet_dev` code. `tx_ring_bufs` carries frames from Ethernet toward the radios in 16 slots per priority and `rx_ring_bufs` carries them back in 16, both in `Common/Inc/RingBuffer.hpp`.
  - CM4's side is `EthDriver` and `mradio.cpp`, where `handleEthRx` fills `tx_ring_bufs` and `checkRxBuf` empties `rx_ring_bufs`.
  - Each reader takes from the highest priority ring that holds a frame first.
  - A writer fills a slot in place between `reserve` and `push`, and a reader uses it in place between `front` and `pop`.
  - Each ring has one producer core and one consumer core, so ordered loads and stores of the indices are enough.
  - The producer releases a hardware semaphore after a push, which interrupts the other core. HSEM 1 wakes CM7 and HSEM 2 wakes CM4, and HSEM 0 stays the boot handshake.
- Copying across power domains with a CPU is slow, measured on one 1536-byte slot.
  - CM7 took 26,900 cycles to read it from SRAM4 and 18,700 to read it from uncached AXI SRAM.
  - CM4 took 26,800 cycles to write it into AXI SRAM and 13,500 into SRAM4.
- So the block sits in AXI SRAM, and neither CPU copies a frame across.
  - CM4 copies a received frame into a slot with DMA2 in about 1,600 cycles, see `eth_bridge::copy_to_ring`.
  - The Ethernet DMA sends a frame straight from its slot.
  - CM7 caches the block write-through, and `eth_bridge::refresh` drops its copy of an index, a slot or a status field before reading what CM4 wrote.
  - The M7 does not cache shareable memory, so MPU region 2 is non-shareable.
- No counter in the block is changed with a read-modify-write, since each has one writing core, and CM7 bus faulted on `ldrex` to SRAM4.
- CM7 clears the block and writes the MAC address into it before it releases CM4 at boot.
  - SRAM keeps its contents across a reset, so a stale ring would otherwise survive.
  - CM4 bus faults on reads of the unique ID at `0x1FF1E800`, so it cannot derive the address itself.
- CM4 publishes the port state and its load in the block, which CM7 reads for `local.system.eth`, `local.system.cm4_load_pct` and the netif link.
- CM4 has 12 receive descriptors and 16 buffers, since 4 descriptors overflowed the MAC's FIFO at 80 Mbps.
  - The 12 descriptors, 4 transmit descriptors and their offsets in SRAM3 match Nate's `ethernet_dev` code.
  - The 4 spare buffers are ours. Nate's code has one buffer per descriptor.
  - `HAL_ETH_ReadData` refills a descriptor with the next pool buffer before it returns the frame, so with no spares the DMA can overwrite a frame while CM4 is still reading it.
  - With 4 spares, a buffer goes back to the DMA only after 4 more frames, and CM4 finishes each frame before it reads the next.
  - `ETH_RX_BUFFER_CNT` in `CM4/Core/Src/EthDriver.cpp` sets the count.

## CM7 heap

- One heap_5 heap serves FreeRTOS, malloc, lwIP, WHD and morselib.
  - Its first region is all of DTCM, its second is the AXI SRAM between the end of `.bss` and the frame block, and its third is the AXI SRAM between the frame block and the main stack.
  - `CM7/mradio_CM7.ld` sizes both, and `heap_regions.cpp` hands them to FreeRTOS, so the AXI region follows the statics as code changes.
  - Together they came to about 564 KB, where the old fixed heap was 256 KB.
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
- morselib asks the block before it sends with traveling pilots.
  - The first word must be `0x4B4E4F42`.
  - The next three bytes are reserved, and the last byte turns HaLow traveling pilots off when it is 0.
  - Writing `0xFFFFFFFF` as the second word, or a power cycle, sends with them again when the peer supports them.

```sh
STM32_Programmer_CLI -c port=SWD sn=<serial> mode=HOTPLUG -w32 0x3800FFF8 0x4B4E4F42 0x00FFFFFF
```
