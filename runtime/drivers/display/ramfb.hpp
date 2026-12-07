#pragma once

// QEMU ramfb display, configured through the fw_cfg DMA interface (MMIO
// fw_cfg, as on QEMU virt). The guest owns the pixel memory; QEMU scans it
// out on every refresh. Run QEMU with `-device ramfb`.

#include "hw/hw.hpp"

// Sets up a 1024×768 XRGB8888 frame buffer through the fw_cfg device
// (compatible "qemu,fw-cfg-mmio"); reports the result on the console.
// false: no ramfb device (the display stays off).
[[nodiscard]] bool ramfb_init(const HwDevice& fw_cfg);

// Copies what changed in the 1bpp shadow buffer to the screen.
void ramfb_flush();
