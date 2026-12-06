// x86-64 CPU layer: x87 initialisation, halt, and the exception report.
// Devices (UART, VGA text, timer, display) belong to the board.

#include "arch/arch.hpp"
#include "hal.hpp"

void arch_init() {
    // Initialise the x87 FPU (needed for double arithmetic in Out_Real).
    asm volatile("fninit");
}

[[noreturn]] void hal_halt() {
    asm volatile("cli");
    for (;;)
        asm volatile("hlt");
}

// Called by the IDT stubs in boot.S for every CPU exception: report and stop.
extern "C" [[noreturn]] void hal_exception(uint64_t vector, uint64_t error, uint64_t rip,
                                           uint64_t cr2) {
    hal_puts("\n*** exception ");
    hal_put_hex(vector);
    hal_puts(" error=");
    hal_put_hex(error);
    hal_puts(" RIP=");
    hal_put_hex(rip);
    hal_puts(" CR2=");
    hal_put_hex(cr2);
    hal_puts("\n");
    hal_halt();
}
