/* SRAM4 holds the frames crossing between the cores, CM7's MPU region 1 maps it uncached */
MEMORY
{
  RAM_D3_SRAM4 (rw) : ORIGIN = 0x38000000, LENGTH = 64K
}

SECTIONS
{
  .eth_bridge (NOLOAD) :
  {
    KEEP(*(.eth_bridge))
    KEEP(*(.TxRingBuffer))
    KEEP(*(.RxRingBuffer))
  } >RAM_D3_SRAM4

  /* CM7's debug_knobs.cpp, never zeroed so a value a debugger writes survives a reset */
  .debug_knobs ORIGIN(RAM_D3_SRAM4) + LENGTH(RAM_D3_SRAM4) - 8 (NOLOAD) :
  {
    KEEP(*(.debug_knobs))
  } >RAM_D3_SRAM4
}

/* both cores must agree on where the shared block starts */
ASSERT(ADDR(.eth_bridge) == 0x38000000, "the eth bridge block moved off the start of SRAM4")
ASSERT(ADDR(.eth_bridge) + SIZEOF(.eth_bridge) <= ADDR(.debug_knobs), "the ring buffers ran into the debug knobs")
ASSERT(SIZEOF(.debug_knobs) <= 8, "the debug knobs outgrew the last 8 bytes of SRAM4")
