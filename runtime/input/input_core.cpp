// Input core: HAL_Mouse and HAL_Keyboard for Project Oberon's Input.Mod,
// fed by the board's input drivers. See input.hpp and input-drivers-plan.md.
//
// HAL_Mouse is polled continuously by Oberon.Loop, so it also refreshes the
// display (hal_display_flush) at most every FLUSH_INTERVAL_MS.

#include "input/input.hpp"

#include "drivers/driver.hpp"
#include "platform/hal.hpp"

// ---------------------------------------------------------------------------
// Drivers
// ---------------------------------------------------------------------------

static constexpr unsigned MAX_ACTIVE = 8;
static const InputDriver* active[MAX_ACTIVE];
static unsigned active_count;

// ---------------------------------------------------------------------------
// Pointer: kept in Oberon's coordinates (x from the left, y from the bottom)
// and Oberon's button bits (2 = left/ML, 1 = middle/MM, 0 = right/MR).
// ---------------------------------------------------------------------------

static int32_t ptr_x, ptr_y;
static uint32_t ptr_keys;

static int32_t clamp(int64_t v, int32_t hi) {
    return v < 0 ? 0 : v > hi ? hi : static_cast<int32_t>(v);
}

void input_pointer_abs(uint32_t x, uint32_t y, uint32_t x_max, uint32_t y_max) {
    if (x_max == 0 || y_max == 0)
        return;
    int64_t sx = int64_t(x) * (FB_W - 1) / x_max;
    int64_t sy = int64_t(y) * (FB_H - 1) / y_max; // from the top
    ptr_x = clamp(sx, FB_W - 1);
    ptr_y = clamp((FB_H - 1) - sy, FB_H - 1);
}

void input_pointer_rel(int32_t dx, int32_t dy) {
    ptr_x = clamp(int64_t(ptr_x) + dx, FB_W - 1);
    ptr_y = clamp(int64_t(ptr_y) - dy, FB_H - 1); // device y grows downwards
}

void input_pointer_buttons(uint32_t buttons) {
    ptr_keys = ((buttons & BTN_LEFT) ? 4u : 0u) | ((buttons & BTN_MIDDLE) ? 2u : 0u) |
               ((buttons & BTN_RIGHT) ? 1u : 0u);
}

// ---------------------------------------------------------------------------
// Keyboard: a FIFO of PS/2 set-2 scan codes
// ---------------------------------------------------------------------------

static uint8_t kbd_fifo[64];
static unsigned kbd_head, kbd_tail; // head == tail: empty

static_assert(INPUT_KEY_MAX_SEQUENCE < sizeof(kbd_fifo));

unsigned input_key_space() {
    return (kbd_head + sizeof(kbd_fifo) - kbd_tail - 1) % sizeof(kbd_fifo);
}

bool input_key_codes(const uint8_t* codes, unsigned n) {
    if (n > INPUT_KEY_MAX_SEQUENCE || n > input_key_space())
        return false;
    for (unsigned i = 0; i < n; ++i) {
        kbd_fifo[kbd_tail] = codes[i];
        kbd_tail = (kbd_tail + 1) % sizeof(kbd_fifo);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Set-up and polling
// ---------------------------------------------------------------------------

static constexpr int64_t FLUSH_INTERVAL_MS = 40;
static int64_t last_flush;

void input_init() {
    ptr_x = FB_W / 2;
    ptr_y = FB_H / 2;
    ptr_keys = 0;
    kbd_head = kbd_tail = 0;
    last_flush = -FLUSH_INTERVAL_MS;
    active_count = 0;

    InputDriverTable table = board_input_drivers();
    for (unsigned i = 0; i < table.count && active_count < MAX_ACTIVE; ++i) {
        const InputDriver* d = table.drivers[i];
        if (d->probe() && d->init())
            active[active_count++] = d;
    }
}

void input_poll() {
    for (unsigned i = 0; i < active_count; ++i)
        active[i]->poll();
}

// ---------------------------------------------------------------------------
// The HAL functions Input.Mod calls
// ---------------------------------------------------------------------------

extern "C" int64_t HAL_Keyboard() {
    input_poll();
    if (kbd_head == kbd_tail)
        return 0;
    uint8_t code = kbd_fifo[kbd_head];
    kbd_head = (kbd_head + 1) % sizeof(kbd_fifo);
    return code;
}

// The RISC5 mouse word: x[9:0], y[21:12], keys[26:24], and bit 28 set
// while a keyboard scan code is waiting.
extern "C" int64_t HAL_Mouse() {
    input_poll();
    int64_t now = HAL_Time();
    if (now - last_flush >= FLUSH_INTERVAL_MS) {
        hal_display_flush();
        last_flush = now;
    }
    int64_t w = (int64_t(ptr_keys) << 24) | (int64_t(ptr_y) << 12) | int64_t(ptr_x);
    if (kbd_head != kbd_tail)
        w |= int64_t(1) << 28;
    return w;
}
