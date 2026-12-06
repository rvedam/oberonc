// 16550 UART on x86 I/O ports (polled). See ns16550.hpp.

#include "drivers/uart/ns16550.hpp"

#include "arch_io.hpp"

void ns16550_init(const Ns16550Port& u, uint32_t baud) {
    // Divisor = clock / (16 × baud), e.g. 1.8432 MHz at 38400 baud: 3.
    uint16_t div = static_cast<uint16_t>(u.clock_hz / (16 * baud));
    outb(u.port + 1, 0x00);              // disable interrupts
    outb(u.port + 3, 0x80);              // DLAB on: divisor registers
    outb(u.port + 0, div & 0xFF);        // divisor low byte
    outb(u.port + 1, (div >> 8) & 0xFF); // divisor high byte
    outb(u.port + 3, 0x03);              // 8N1, DLAB off
    outb(u.port + 2, 0xC7);              // enable and clear FIFOs, 14-byte threshold
    outb(u.port + 4, 0x0B);              // RTS, DTR, OUT2
}

void ns16550_putc(const Ns16550Port& u, char c) {
    while (!(inb(u.port + 5) & 0x20)) { // LSR: transmit holding register empty
    }
    outb(u.port, static_cast<uint8_t>(c));
}

int ns16550_getc(const Ns16550Port& u) {
    if (inb(u.port + 5) & 0x01) // LSR: data ready
        return static_cast<int>(inb(u.port));
    return -1;
}
