/* Wraps stm32h745xx_flash_CM7.ld, which stays as CubeMX generates it */
/* The extensions come first, since an input section goes to the first rule that matches it */
INCLUDE wifi.ld
INCLUDE sram4.ld
INCLUDE stm32h745xx_flash_CM7.ld

/* heap_5 regions for heap_regions.cpp, in ascending address order */
__dtcm_heap_start = ORIGIN(DTCMRAM);
__dtcm_heap_size = LENGTH(DTCMRAM);
__axi_heap_start = ALIGN(end, 8);
__axi_heap_size = _estack - _Min_Stack_Size - __axi_heap_start;
ASSERT(__axi_heap_size >= 256K, "AXI SRAM keeps at least the old 256 KB heap")
