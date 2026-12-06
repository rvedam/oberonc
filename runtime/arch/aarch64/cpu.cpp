// AArch64 CPU layer: FPU/SIMD enable, halt, and the exception report.
// Devices (UART, timer use, display) belong to the board.

#include "arch/arch.hpp"
#include "hal.hpp"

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
