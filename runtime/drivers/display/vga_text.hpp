#pragma once

// PC VGA text mode (80×25 at 0xB8000, light grey on black): a console
// mirror for boot messages.

#include "compat_stdint.hpp"

void vga_text_init(uintptr_t buffer);
void vga_text_putc(char c);
