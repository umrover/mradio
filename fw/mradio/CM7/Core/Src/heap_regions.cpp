#include <cstddef>

#include "FreeRTOS.h"

extern "C" {
extern std::byte __dtcm_heap_start[];
extern std::byte __dtcm_heap_size[];
extern std::byte __axi_heap_start[];
extern std::byte __axi_heap_size[];

// DTCM first, which the early stacks fill, then whatever AXI SRAM the statics leave, sized by mradio_CM7.ld
HeapRegion_t mradio_heap_regions[] = {
    {reinterpret_cast<uint8_t *>(__dtcm_heap_start), reinterpret_cast<size_t>(__dtcm_heap_size)},
    {reinterpret_cast<uint8_t *>(__axi_heap_start), reinterpret_cast<size_t>(__axi_heap_size)},
    {nullptr, 0},
};
}
