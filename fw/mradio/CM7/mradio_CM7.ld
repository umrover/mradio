/* Wraps stm32h745xx_flash_CM7.ld, which stays as CubeMX generates it */
/* The extensions come first, since an input section goes to the first rule that matches it */
INCLUDE wifi.ld
INCLUDE sram4.ld
INCLUDE eth_bridge.ld
INCLUDE stm32h745xx_flash_CM7.ld

/* heap_5 regions for heap_regions.cpp, in ascending address order */
__dtcm_heap_start = ORIGIN(DTCMRAM);
__dtcm_heap_size = LENGTH(DTCMRAM);
__axi_heap_start = ALIGN(end, 8);
__axi_heap_size = ORIGIN(RAM_D1_ETH_BRIDGE) - __axi_heap_start;
__axi_heap_high_start = ORIGIN(RAM_D1_ETH_BRIDGE) + LENGTH(RAM_D1_ETH_BRIDGE);
__axi_heap_high_size = _estack - _Min_Stack_Size - __axi_heap_high_start;
ASSERT(end <= ORIGIN(RAM_D1_ETH_BRIDGE), "the CM7 statics ran into the eth bridge block")
ASSERT(__axi_heap_size + __axi_heap_high_size >= 256K, "AXI SRAM keeps at least the old 256 KB heap")
