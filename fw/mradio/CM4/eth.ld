/* SRAM3 holds the Ethernet DMA descriptors and buffers, and CM4 has no cache to keep in step */
MEMORY
{
  RAM_D2_SRAM3 (rw) : ORIGIN = 0x30040000, LENGTH = 32K
}

SECTIONS
{
  .eth_dma (NOLOAD) :
  {
    *(.RxDescripSection)
    *(.TxDescripSection)
    *(.Rx_PoolSection)
    *(.eth_buffers)
  } >RAM_D2_SRAM3
}
