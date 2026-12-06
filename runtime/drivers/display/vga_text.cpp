// PC VGA text-mode console. See vga_text.hpp.

#include "drivers/display/vga_text.hpp"

static constexpr int VGA_COLS = 80;
static constexpr int VGA_ROWS = 25;

static volatile uint16_t* vga_buf;
static int vga_col = 0;
static int vga_row = 0;

void vga_text_init(uintptr_t buffer) {
    vga_buf = reinterpret_cast<volatile uint16_t*>(buffer);
}

static void vga_scroll() {
    // copy rows 1..24 → 0..23
    for (int r = 0; r < VGA_ROWS - 1; ++r)
        for (int c = 0; c < VGA_COLS; ++c)
            vga_buf[r * VGA_COLS + c] = vga_buf[(r + 1) * VGA_COLS + c];
    // blank last row
    for (int c = 0; c < VGA_COLS; ++c)
        vga_buf[(VGA_ROWS - 1) * VGA_COLS + c] = 0x0720; // space, attr 0x07
}

void vga_text_putc(char c) {
    if (!vga_buf)
        return;
    if (c == '\n') {
        vga_col = 0;
        ++vga_row;
    } else {
        vga_buf[vga_row * VGA_COLS + vga_col] =
            static_cast<uint16_t>(0x0700 | static_cast<uint8_t>(c));
        ++vga_col;
        if (vga_col >= VGA_COLS) {
            vga_col = 0;
            ++vga_row;
        }
    }
    if (vga_row >= VGA_ROWS) {
        vga_scroll();
        vga_row = VGA_ROWS - 1;
    }
}
