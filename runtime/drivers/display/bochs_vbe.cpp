// Bochs/QEMU VBE display. See bochs_vbe.hpp.
//
// Display.Mod draws into the shared 1bpp shadow buffer (framebuffer.cpp);
// bochs_vbe_flush lets fb_expand_xrgb copy changes into the 32bpp linear
// frame buffer.

#include "drivers/display/bochs_vbe.hpp"

#include "arch_io.hpp"
#include "hal.hpp"

static uint16_t vbe_port; // index register; data at +1

static inline void vbe_write(uint16_t idx, uint16_t val) {
    outw(vbe_port, idx);
    outw(vbe_port + 1, val);
}
static inline uint16_t vbe_read(uint16_t idx) {
    outw(vbe_port, idx);
    return inw(vbe_port + 1);
}

static uint32_t* vbe_lfb = nullptr; // null until a mode is set

bool bochs_vbe_present(uint16_t port) {
    vbe_port = port;
    return (vbe_read(0x0) & 0xFFF0) == 0xB0C0; // ID tag 0xB0C0..0xB0C5
}

bool bochs_vbe_init(uint16_t port, uintptr_t lfb) {
    if (!bochs_vbe_present(port))
        return false;
    vbe_write(0x4, 0x0);  // disable VBE
    vbe_write(0x1, FB_W); // XRES
    vbe_write(0x2, FB_H); // YRES
    vbe_write(0x3, 32);   // BPP = 32 (XRGB8888)
    vbe_write(0x4, 0x41); // enable + linear framebuffer mode
    if (lfb == 0)
        return false;
    vbe_lfb = reinterpret_cast<uint32_t*>(lfb);
    return true;
}

void bochs_vbe_flush() {
    if (vbe_lfb)
        fb_expand_xrgb(vbe_lfb);
}
