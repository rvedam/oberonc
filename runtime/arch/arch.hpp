#pragma once

// Architecture layer: the CPU, and nothing else (input-drivers-plan.md:
// "the architecture owns the CPU, the board owns every device").
//
// Implemented once per CPU architecture in runtime/arch/<arch>/:
//   boot.S      entry, CPU mode set-up, MMU on, stack, BSS, then
//               hal_init → oberon_main → hal_halt
//   cpu.cpp     the functions below, hal_halt and the exception report
//   arch_io.hpp register access for drivers (MMIO, barriers, port I/O)
// A board (runtime/board/<board>/) supplies the memory map, the devices and
// the linker script.

#include "compat_stdint.hpp"

// CPU set-up that must happen before any other C++ runs: FPU/SIMD enable,
// x87 initialisation. Called first by hal_init.
void arch_init();
