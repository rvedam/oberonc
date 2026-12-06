#pragma once

// AArch64 register access for drivers. Devices are mapped Device-nGnRnE
// (runtime/arch/aarch64/boot.S), so accesses reach the device in program
// order; volatile keeps the compiler from merging or reordering them.

#include "compat_stdint.hpp"

inline uint32_t mmio_read32(uintptr_t addr) {
    return *reinterpret_cast<volatile uint32_t*>(addr);
}
inline void mmio_write32(uintptr_t addr, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(addr) = v;
}
inline void mmio_write64(uintptr_t addr, uint64_t v) {
    *reinterpret_cast<volatile uint64_t*>(addr) = v;
}

// Orders memory accesses with respect to devices (e.g. before telling a
// device to read a buffer in RAM, and after it reports completion).
inline void io_barrier() {
#ifdef __aarch64__
    asm volatile("dsb sy" ::: "memory");
#endif
}

// The generic timer's virtual counter and its frequency in Hz.
inline uint64_t arch_counter() {
    uint64_t cnt = 0;
#ifdef __aarch64__
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(cnt));
#endif
    return cnt;
}
inline uint64_t arch_counter_hz() {
    uint64_t frq = 1000;
#ifdef __aarch64__
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
#endif
    return frq;
}
