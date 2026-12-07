// DMA buses: bus addresses, a DMA memory pool, and cache maintenance.
// See hw.hpp.

#include "hw/hw.hpp"

// Memory for device rings and buffers. Static, so its physical address is
// fixed. Alignment is applied to the bus address (what the device sees),
// so the pool's own alignment only saves padding.
static constexpr uint64_t POOL_SIZE = 1024 * 1024;
alignas(4096) static uint8_t pool[POOL_SIZE];
static uint64_t pool_used;

bool dma_bus_address(const DmaBus& bus, const void* cpu, uint64_t size, uint64_t* out) {
    uint64_t phys = arch_virt_to_phys(cpu);
    if (size == 0 || phys + size < phys)
        return false;
    if (phys < bus.phys_base || phys + size > bus.phys_base + bus.size)
        return false; // the bus cannot reach (all of) it
    *out = phys - bus.phys_base + bus.bus_base;
    return true;
}

bool dma_alloc(const DmaBus& bus, uint64_t size, uint64_t align, DmaBuffer* out) {
    if (size == 0 || align == 0 || (align & (align - 1)) != 0)
        return false;
    // The bus address of the pool's first free byte, then the padding that
    // aligns it.
    if (pool_used >= POOL_SIZE)
        return false;
    uint64_t free_bus;
    if (!dma_bus_address(bus, pool + pool_used, 1, &free_bus))
        return false;
    uint64_t start = pool_used + ((align - (free_bus & (align - 1))) & (align - 1));
    if (start > POOL_SIZE || size > POOL_SIZE - start)
        return false;
    uint64_t busaddr;
    if (!dma_bus_address(bus, pool + start, size, &busaddr))
        return false; // the bus reaches only part of the pool
    for (uint64_t i = 0; i < size; ++i)
        pool[start + i] = 0;
    pool_used = start + size;
    *out = {pool + start, busaddr, size};
    return true;
}

void dma_sync_for_device(const DmaBus& bus, const void* cpu, uint64_t size) {
    if (!bus.coherent)
        arch_cache_clean(cpu, size);
}

void dma_sync_for_cpu(const DmaBus& bus, const void* cpu, uint64_t size) {
    if (!bus.coherent)
        arch_cache_invalidate(cpu, size);
}
