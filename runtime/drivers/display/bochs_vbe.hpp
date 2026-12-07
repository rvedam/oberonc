#pragma once

// Bochs/QEMU VBE display (`-vga std`): mode set through I/O ports
// 0x1CE/0x1CF, pixels in a linear frame buffer (PCI BAR 0 of device
// 1234:1111, found by the board).

#include "compat_stdint.hpp"

// Is a Bochs VBE adapter present at index/data I/O ports `port`/`port + 1`
// (0x1CE on the PC)?
[[nodiscard]] bool bochs_vbe_present(uint16_t port);

// Sets 1024×768×32 and uses the linear frame buffer at `lfb` (a CPU
// address). false: no adapter.
[[nodiscard]] bool bochs_vbe_init(uint16_t port, uintptr_t lfb);

// Copies what changed in the 1bpp shadow buffer to the screen.
void bochs_vbe_flush();
