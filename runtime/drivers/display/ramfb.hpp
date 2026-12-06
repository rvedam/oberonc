#pragma once

// QEMU ramfb display, configured through the fw_cfg DMA interface (MMIO
// fw_cfg, as on QEMU virt). The guest owns the pixel memory; QEMU scans it
// out on every refresh. Run QEMU with `-device ramfb`.

#include "compat_stdint.hpp"

// Sets up a 1024×768 XRGB8888 frame buffer; reports the result on the
// console. false: no ramfb device (the display stays off).
bool ramfb_init(uintptr_t fw_cfg_base);

// Copies what changed in the 1bpp shadow buffer to the screen.
void ramfb_flush();
