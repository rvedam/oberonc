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

static constexpr Pl011 uart = {0x09000000UL, 24000000};
static constexpr uintptr_t FW_CFG_BASE = 0x09020000UL;

void board_init() {
    pl011_init(uart, 38400);
    ramfb_init(FW_CFG_BASE);
}

void hal_putc(char c) {
    pl011_putc(uart, c);
}

int hal_getc() {
    return pl011_getc(uart);
}

int64_t HAL_Time() {
    return static_cast<int64_t>(arch_counter() / (arch_counter_hz() / 1000));
}

void hal_display_flush() {
    ramfb_flush();
}

static const InputDriver* const input_drivers[] = {&serial_keyboard_driver};

InputDriverTable board_input_drivers() {
    return {input_drivers, sizeof input_drivers / sizeof input_drivers[0]};
}
