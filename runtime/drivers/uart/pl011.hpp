#pragma once

// ARM PrimeCell PL011 UART: QEMU virt, Raspberry Pi 1–4 (and the Pi 5's
// debug UART). Polled, 8N1, FIFOs on.

#include "compat_stdint.hpp"

struct Pl011 {
    uintptr_t base;    // CPU address of the registers
    uint32_t clock_hz; // UARTCLK
};

void pl011_init(const Pl011& u, uint32_t baud);
void pl011_putc(const Pl011& u, char c);
int pl011_getc(const Pl011& u); // -1 if nothing has arrived
