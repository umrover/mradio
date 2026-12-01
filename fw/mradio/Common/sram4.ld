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
  } >RAM_D3_SRAM4
}

/* both cores must agree on where the shared block starts */
ASSERT(ADDR(.eth_bridge) == 0x38000000, "the eth bridge block moved off the start of SRAM4")
