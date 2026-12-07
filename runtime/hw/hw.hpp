#pragma once

// Platform services shared by every driver (input-drivers-plan.md, layer 5):
//   - the hardware description: which devices a board has, and where;
//   - DMA buses: how a device on a bus sees memory;
//   - map_mmio: a CPU address for a device's registers.
//
// Addresses are explicit-width everywhere: uint64_t for physical and bus
// addresses (devices can sit above 4 GiB even on 32-bit CPUs), uintptr_t
// for CPU addresses.

#include "compat_stdint.hpp"

// Is [addr, addr + size) non-empty and inside [base, base + limit)? Written
// without computing either end, so ranges that reach the top of the address
// space (base + limit == 2^64) work.
[[nodiscard]] constexpr bool hw_range_within(uint64_t addr, uint64_t size, uint64_t base,
                                             uint64_t limit) {
    return size != 0 && addr >= base && addr - base < limit && size <= limit - (addr - base);
}

// ---------------------------------------------------------------------------
// DMA buses
// ---------------------------------------------------------------------------

// How devices on one bus see RAM, as a device-tree dma-ranges entry: the
// physical range [phys_base, phys_base + size) appears to them at bus_base.
// Only memory in that range is reachable. Examples: QEMU and the PC use
// physical addresses (bus_base = phys_base = 0); BCM2835–2837 peripherals
// see RAM at an alias (+0x40000000 or +0xC0000000); a Pi 4 PCIe device
// sees the inbound window. coherent: DMA sees the CPU caches (no cache
// maintenance needed).
struct DmaBus {
    const char* name;
    uint64_t bus_base;
    uint64_t phys_base;
    uint64_t size;
    bool coherent;
};

// Memory a device on `bus` can use: its CPU pointer and its bus address.
struct DmaBuffer {
    void* cpu;
    uint64_t bus;
    uint64_t size;
};

// The bus address of [cpu, cpu + size) for devices on `bus`; false if the
// bus cannot reach all of it.
[[nodiscard]] bool dma_bus_address(const DmaBus& bus, const void* cpu, uint64_t size,
                                   uint64_t* out);

// Zeroed memory from the DMA pool that `bus` can reach, its bus address
// aligned to `align` (a power of two; on a bus that sees RAM at an offset
// not a multiple of `align`, the CPU address is then not aligned). false if
// the pool is exhausted or the bus cannot reach the pool.
[[nodiscard]] bool dma_alloc(const DmaBus& bus, uint64_t size, uint64_t align, DmaBuffer* out);

// Cache maintenance around DMA, done only on non-coherent buses:
//   dma_sync_for_device: before a device reads memory the CPU wrote.
//   dma_sync_for_cpu:    before the CPU reads memory a device wrote.
void dma_sync_for_device(const DmaBus& bus, const void* cpu, uint64_t size);
void dma_sync_for_cpu(const DmaBus& bus, const void* cpu, uint64_t size);

// ---------------------------------------------------------------------------
// Hardware description
// ---------------------------------------------------------------------------

enum class HwSpace : uint8_t {
    Mmio,   // base is a physical address
    IoPort, // base is an x86 I/O port
};

// One device. Tables use designated initializers, so every value is bound
// to the field it names (out-of-order designators are a warning, an error
// with OBERONC_WERROR). `compatible` uses device-tree names ("arm,pl011"),
// so that a device-tree reader can later fill the same records.
struct HwDevice {
    const char* compatible;
    HwSpace space;
    uint64_t base;
    uint64_t size;
    uint32_t clock_hz = 0;       // input clock where the driver needs it (UARTs)
    const DmaBus* dma = nullptr; // the bus the device masters, if any
};

struct HwDeviceTable {
    const HwDevice* devices;
    unsigned count;
};

// The `index`-th device (0, 1, ...) compatible with `compatible`; null if
// there is none. The board's table is the source today (hw_static.cpp).
[[nodiscard]] const HwDevice* hw_find(const char* compatible, unsigned index = 0);

// ---------------------------------------------------------------------------
// Device memory
// ---------------------------------------------------------------------------

// A CPU address for the device registers at physical [phys, phys + size);
// 0 if they cannot be mapped. The memory type is the board's boot mapping:
// QEMU virt maps its device window Device-nGnRnE and never executable; the
// PC maps the first 4 GiB with plain page entries, so the firmware's MTRRs
// make the PCI hole uncached (or write-combining). Drivers must not rely on
// more than that until the page tables set device attributes themselves.
[[nodiscard]] uintptr_t map_mmio(uint64_t phys, uint64_t size);

// map_mmio for a device; its I/O port for HwSpace::IoPort devices.
[[nodiscard]] uintptr_t hw_map(const HwDevice& dev);

// ---------------------------------------------------------------------------
// Supplied by the board (static description) and the architecture
// ---------------------------------------------------------------------------

HwDeviceTable board_hw_devices();

// Physical ranges the board's boot-time page tables map as device memory.
struct MmioWindow {
    uint64_t base;
    uint64_t size;
};
struct MmioWindowTable {
    const MmioWindow* windows;
    unsigned count;
};
MmioWindowTable board_mmio_windows();

// Architecture: CPU address ↔ physical address, and data-cache maintenance
// by address range (no-ops where caches and DMA are coherent).
uint64_t arch_virt_to_phys(const void* cpu);
void arch_cache_clean(const void* cpu, uint64_t size);
void arch_cache_invalidate(const void* cpu, uint64_t size);
