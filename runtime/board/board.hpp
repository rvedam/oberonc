#pragma once

// Board layer: every device (input-drivers-plan.md: "the architecture owns
// the CPU, the board owns every device").
//
// A board lives in runtime/board/<board>/ and provides:
//   board.cmake  its CPU architecture, sources, and QEMU machine arguments
//   kernel.ld    the linker script (load address, memory layout)
//   board.cpp    board_init below, and the device-backed HAL functions:
//                hal_putc, hal_getc (console), HAL_Time (timer),
//                hal_display_flush (display), board_input_drivers (input)
// Boards are built from the shared drivers in runtime/drivers/.

// Brings up the console, timer and display, in that order (the console
// first, so the others can report). Called by hal_init after arch_init.
void board_init();
