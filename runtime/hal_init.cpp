// hal_init: the one place that brings the kernel's layers up, in order.
// Called by the architecture's boot.S before oberon_main.

#include "arch/arch.hpp"
#include "board/board.hpp"
#include "hal.hpp"
#include "input/input.hpp"

void hal_init() {
    arch_init();  // CPU: FPU/SIMD before any other C++ code
    board_init(); // devices: console, timer, display
    input_init(); // input drivers (after the console: the serial keyboard reads it)
}
