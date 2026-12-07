// Board: QEMU `virt` machine (aarch64).
//
//   console  PL011 UART at 0x09000000 (24 MHz UARTCLK), 38400 baud 8N1
//   timer    the CPU's generic timer
//   display  ramfb through fw_cfg at 0x09020000 (QEMU -device ramfb)
//   input    serial keyboard bridge
// The memory map (identity, devices below 1 GiB) is in memory_map.S.

#include "arch_io.hpp"
#include "board/board.hpp"
#include "drivers/display/ramfb.hpp"
#include "drivers/driver.hpp"
#include "drivers/uart/pl011.hpp"
#include "hal.hpp"
#include "hw/counter.hpp"
#include "hw/hw.hpp"

// ---------------------------------------------------------------------------
// Hardware description (QEMU hw/arm/virt.c)
// ---------------------------------------------------------------------------

// The console UART, also the boot console (below).
static constexpr uint64_t UART_BASE = 0x09000000;
static constexpr uint32_t UART_CLOCK_HZ = 24000000;

// Devices DMA with physical addresses, coherently, to all RAM.
static constexpr DmaBus system_bus = {"system", 0, 0, 0x100000000ULL, true};

static const HwDevice devices[] = {
    {"arm,pl011", HwSpace::Mmio, UART_BASE, 0x1000, UART_CLOCK_HZ, nullptr},
    {"qemu,fw-cfg-mmio", HwSpace::Mmio, 0x09020000, 0x18, 0, &system_bus},
};

HwDeviceTable board_hw_devices() {
    return {devices, sizeof devices / sizeof devices[0]};
}

// memory_map.S: the first GiB is device memory.
static const MmioWindow mmio_windows[] = {{0x00000000, 0x40000000}};

MmioWindowTable board_mmio_windows() {
    return {mmio_windows, sizeof mmio_windows / sizeof mmio_windows[0]};
}

// ---------------------------------------------------------------------------
// Board set-up, console, timer, display, input
// ---------------------------------------------------------------------------

// Boot console: the UART at its fixed address, already enabled by QEMU (and
// by the firmware on real boards), so an exception before board_init can
// still be reported. board_init then sets it up from the description.
static Pl011 uart = {UART_BASE, UART_CLOCK_HZ};

void board_init() {
    // Without the console there is nowhere to report a failure: stop.
    const HwDevice* u = hw_find("arm,pl011");
    uintptr_t base = u ? hw_map(*u) : 0;
    if (base == 0)
        hal_halt();
    uart = {base, u->clock_hz};
    pl011_init(uart, 38400);
    if (const HwDevice* fw_cfg = hw_find("qemu,fw-cfg-mmio"))
        ramfb_init(*fw_cfg);
}

void hal_putc(char c) {
    pl011_putc(uart, c);
}

int hal_getc() {
    return pl011_getc(uart);
}

// The generic timer's frequency (CNTFRQ_EL0) is set by firmware; QEMU's
// is 62.5 MHz, which stands in if it was left at 0.
static constexpr uint64_t TIMER_FALLBACK_HZ = 62500000;

int64_t HAL_Time() {
    uint64_t hz = arch_counter_hz();
    return static_cast<int64_t>(counter_to_ms(arch_counter(), hz ? hz : TIMER_FALLBACK_HZ));
}

void hal_display_flush() {
    ramfb_flush();
}

static const InputDriver* const input_drivers[] = {&serial_keyboard_driver};

InputDriverTable board_input_drivers() {
    return {input_drivers, sizeof input_drivers / sizeof input_drivers[0]};
}
