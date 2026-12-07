// map_mmio for boards whose boot code identity-maps their device windows
// (board_mmio_windows) as device memory: QEMU virt and the PC today. A
// device's CPU address is then its physical address, provided the whole
// range lies in one window. An architecture that maps on demand (e.g. for
// devices above 4 GiB) replaces this file with one that edits page tables.

#include "hw/hw.hpp"

uintptr_t map_mmio(uint64_t phys, uint64_t size) {
    // Not addressable by this CPU (a 32-bit CPU and a device above 4 GiB).
    constexpr uint64_t cpu_max = UINTPTR_MAX;
    if (size == 0 || phys > cpu_max || size - 1 > cpu_max - phys)
        return 0;
    MmioWindowTable t = board_mmio_windows();
    for (unsigned i = 0; i < t.count; ++i) {
        const MmioWindow& w = t.windows[i];
        if (hw_range_within(phys, size, w.base, w.size))
            return static_cast<uintptr_t>(phys);
    }
    return 0;
}
