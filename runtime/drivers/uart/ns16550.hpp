#pragma once

// 16550-compatible UART on x86 I/O ports (PC COM1 = 0x3F8). Polled, 8N1,
// FIFOs on. (A memory-mapped variant would take a CPU address instead.)

#include "compat_stdint.hpp"

struct Ns16550Port {
    uint16_t port;     // base I/O port
    uint32_t clock_hz; // input clock (PC: 1.8432 MHz)
};

void ns16550_init(const Ns16550Port& u, uint32_t baud);
void ns16550_putc(const Ns16550Port& u, char c);
int ns16550_getc(const Ns16550Port& u); // -1 if nothing has arrived
