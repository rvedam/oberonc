#pragma once

// Input core: the one place that turns input events into what Project
// Oberon's Input.Mod reads through HAL_Mouse and HAL_Keyboard.
//
// Drivers (runtime/drivers/driver.hpp) report events here in their device's
// own terms; the core does everything Oberon-specific: scaling, clamping,
// the y flip (Oberon's y = 0 is the bottom line), the button bits, the
// RISC5 mouse word, and the PS/2 scan-code FIFO. See input-drivers-plan.md.

#include "compat_stdint.hpp"

// Mouse buttons, as drivers report them.
enum : uint32_t {
    BTN_LEFT = 1u << 0,
    BTN_MIDDLE = 1u << 1,
    BTN_RIGHT = 1u << 2,
};

// Sets up the core and every input driver the board offers (probe, then
// init); called once by hal_init. Calling it again starts over: pointer
// centred, no buttons, key FIFO empty, drivers probed anew.
void input_init();

// Calls poll() on every active driver. HAL_Mouse and HAL_Keyboard do this.
void input_poll();

// Pointer events. Coordinates are the device's: x grows to the right,
// y grows downwards.
//   input_pointer_abs: a position in [0, x_max] × [0, y_max] (tablets,
//     touch screens), scaled to the screen.
//   input_pointer_rel: a movement in screen pixels (mice), added to the
//     current position.
// Both clamp the pointer to the screen.
void input_pointer_abs(uint32_t x, uint32_t y, uint32_t x_max, uint32_t y_max);
void input_pointer_rel(int32_t dx, int32_t dy);
// The buttons now held: a BTN_* mask.
void input_pointer_buttons(uint32_t buttons);

// Keyboard events, as PS/2 set-2 scan codes (Input.Mod's native format).
// A driver queues a whole press or release sequence at once, so a release
// is never lost and Shift or Ctrl never stick:
//   input_key_space: how many codes fit now.
//   input_key_codes: queues all n codes, or none if they do not fit.
// INPUT_KEY_MAX_SEQUENCE is the longest sequence a driver may queue.
constexpr unsigned INPUT_KEY_MAX_SEQUENCE = 8;
unsigned input_key_space();
[[nodiscard]] bool input_key_codes(const uint8_t* codes, unsigned n);
