/* SRAM4 holds the debug knobs, CM7's MPU region 1 maps it uncached */
MEMORY
{
  RAM_D3_SRAM4 (rw) : ORIGIN = 0x38000000, LENGTH = 64K
}

SECTIONS
{
  /* CM7's debug_knobs.cpp, never zeroed so a value a debugger writes survives a reset */
  .debug_knobs ORIGIN(RAM_D3_SRAM4) + LENGTH(RAM_D3_SRAM4) - 8 (NOLOAD) :
  {
    KEEP(*(.debug_knobs))
  } >RAM_D3_SRAM4
}

ASSERT(SIZEOF(.debug_knobs) <= 8, "the debug knobs outgrew the last 8 bytes of SRAM4")
