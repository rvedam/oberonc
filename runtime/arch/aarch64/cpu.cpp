// AArch64 CPU layer: FPU/SIMD enable, halt, and the exception report.
// Devices (UART, timer use, display) belong to the board.

#include "arch/arch.hpp"
#include "hal.hpp"
#include "hw/hw.hpp"

void arch_init() {
#ifdef __aarch64__
    // Enable FPU/SIMD at EL1: CPACR_EL1 FPEN = 11b (bits 21:20). Clang may
    // use SIMD registers for any copy, so this comes before other C++ code.
    uint64_t cpacr;
    asm volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
    cpacr |= (3UL << 20);
    asm volatile("msr cpacr_el1, %0" : : "r"(cpacr));
    asm volatile("isb");
#endif
}

// The MMU maps memory one-to-one (the board's _page_table).
uint64_t arch_virt_to_phys(const void* cpu) {
    return reinterpret_cast<uintptr_t>(cpu);
}

#ifdef __aarch64__
// Smallest data-cache line, from CTR_EL0.DminLine (log2 of words).
static uint64_t dcache_line() {
    uint64_t ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return uint64_t(4) << ((ctr >> 16) & 0xF);
}
#endif

// Writes dirty lines of [cpu, cpu + size) back to memory (DC CVAC).
void arch_cache_clean(const void* cpu, uint64_t size) {
#ifdef __aarch64__
    uint64_t line = dcache_line();
    uintptr_t p = reinterpret_cast<uintptr_t>(cpu) & ~(line - 1);
    for (uintptr_t end = reinterpret_cast<uintptr_t>(cpu) + size; p < end; p += line)
        asm volatile("dc cvac, %0" : : "r"(p) : "memory");
    asm volatile("dsb sy" ::: "memory");
#else
    (void)cpu;
    (void)size;
#endif
}

// Drops cached lines of [cpu, cpu + size) so the next reads see memory
// (DC CIVAC: clean and invalidate, so no unrelated dirty data in a shared
// line is lost).
void arch_cache_invalidate(const void* cpu, uint64_t size) {
#ifdef __aarch64__
    uint64_t line = dcache_line();
    uintptr_t p = reinterpret_cast<uintptr_t>(cpu) & ~(line - 1);
    for (uintptr_t end = reinterpret_cast<uintptr_t>(cpu) + size; p < end; p += line)
        asm volatile("dc civac, %0" : : "r"(p) : "memory");
    asm volatile("dsb sy" ::: "memory");
#else
    (void)cpu;
    (void)size;
#endif
}

[[noreturn]] void hal_halt() {
#ifdef __aarch64__
    for (;;)
        asm volatile("wfi");
#else
    for (;;) {
    } // host build: busy loop (never called in practice)
#endif
}

// Exceptions (vector table in boot.S): report and stop.
extern "C" [[noreturn]] void hal_exception(uint64_t kind, uint64_t esr, uint64_t elr,
                                           uint64_t far) {
    hal_puts("\n*** exception ");
    hal_put_hex(kind);
    hal_puts(" ESR=");
    hal_put_hex(esr);
    hal_puts(" ELR=");
    hal_put_hex(elr);
    hal_puts(" FAR=");
    hal_put_hex(far);
    hal_puts("\n");
    hal_halt();
}
