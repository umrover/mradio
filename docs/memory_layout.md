# Flash and RAM layout

From `arm-none-eabi-size -A` built with Release

| Region                 | Address      | Size    | Used by                                      |
| ---------------------- | ------------ | ------- | -------------------------------------------- |
| Bank 1, sectors 0 to 7 | `0x08000000` | 1024 KB | CM7 image, `stm32h745xx_flash_CM7.ld`        |
| Bank 2, sector 0       | `0x08100000` | 128 KB  | CM4 image, `CM4/flash_limit.ld`              |
| Bank 2, sectors 1 to 6 | `0x08120000` | 768 KB  | CM7 Wi-Fi driver and firmware, `CM7/wifi.ld` |
| Bank 2, sector 7       | `0x081E0000` | 128 KB  | Saved config, `storage.cpp`                  |

| Region          | Address      | Size   | Used by                    | Cache                    |
| --------------- | ------------ | ------ | -------------------------- | ------------------------ |
| ITCM            | `0x00000000` | 64 KB  | Unused                     | Not cached               |
| DTCM            | `0x20000000` | 128 KB | Unused                     | Not cached               |
| AXI SRAM        | `0x24000000` | 512 KB | CM7 data, heaps and stacks | D-cache                  |
| SRAM1 and SRAM2 | `0x10000000` | 256 KB | CM4 data, heaps and stacks | CM4 has no cache         |
| SRAM3           | `0x30040000` | 32 KB  | CM4 Ethernet DMA, `CM4/eth.ld` | CM4 has no cache     |
| SRAM4           | `0x38000000` | 64 KB  | Frames between the cores, `Common/sram4.ld` | Uncached on CM7 by MPU region 1 |
| Backup SRAM     | `0x38800000` | 4 KB   | Unused                     |                          |

## Ethernet across the cores

- CM4 owns the Ethernet MAC and PHY, and CM7 keeps lwIP, so Ethernet is one more netif on CM7.
- Frames cross in two rings in SRAM4, one for each direction, with 16 slots of 1536 bytes each.
  - Each ring has one producer core and one consumer core, so ordered loads and stores of the indices are enough.
  - The producer releases a hardware semaphore after a push, which interrupts the other core. HSEM 1 wakes CM7 and HSEM 2 wakes CM4, and HSEM 0 stays the boot handshake.
- CM7 clears the block and writes the MAC address into it before it releases CM4 at boot.
  - SRAM4 keeps its contents across a reset, so a stale ring would otherwise survive.
  - CM4 bus faults on reads of the unique ID at `0x1FF1E800`, so it cannot derive the address itself.
- CM4 publishes the port state in the block, which CM7 reads for `local.system.eth` and the netif link.

