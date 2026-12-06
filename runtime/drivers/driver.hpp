#pragma once

// Driver interface for input devices (see input-drivers-plan.md).
//
// A driver finds its hardware, sets it up, and reports events to the input
// core (runtime/input/input.hpp). It never builds Oberon's mouse word or
// touches the key FIFO directly. Plain function pointers, not virtual
// classes: no RTTI, and the same on every target.

#include "compat_stdint.hpp"

struct InputDriver {
    const char* name;
    // Is the hardware there? Reads only; no side effects.
    bool (*probe)();
    // Sets the device up. false: the driver is not used.
    bool (*init)();
    // Reads pending events and reports them to the input core.
    void (*poll)();
};

// The board's input drivers, in probe order. Every driver whose probe and
// init succeed is used (a tablet and a keyboard can be separate devices).
struct InputDriverTable {
    const InputDriver* const* drivers;
    unsigned count;
};

// Supplied by the board.
InputDriverTable board_input_drivers();

// Drivers available to boards.
extern const InputDriver serial_keyboard_driver; // drivers/serial_keyboard.cpp
