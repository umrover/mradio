/* the frames crossing between the cores, in AXI SRAM, since CM7 took 27k cycles to copy a slot out of SRAM4 */
/* CM7's MPU region 2 caches it write-through, see eth_bridge::refresh, and it is 128 KB aligned for that region */
MEMORY
{
  RAM_D1_ETH_BRIDGE (rw) : ORIGIN = 0x24040000, LENGTH = 128K
}

SECTIONS
{
  .eth_bridge (NOLOAD) :
  {
    KEEP(*(.eth_bridge))
    KEEP(*(.TxRingBuffer))
    KEEP(*(.RxRingBuffer))
  } >RAM_D1_ETH_BRIDGE
}

/* both cores must agree on where the shared block starts */
ASSERT(ADDR(.eth_bridge) == 0x24040000, "the eth bridge block moved off its MPU region")
