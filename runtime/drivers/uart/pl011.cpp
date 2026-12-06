// ARM PrimeCell PL011 UART driver (polled). See pl011.hpp.

#include "drivers/uart/pl011.hpp"

#include "arch_io.hpp"

static constexpr uint32_t UART_DR = 0x000;   // data register
static constexpr uint32_t UART_FR = 0x018;   // flag register
static constexpr uint32_t UART_IBRD = 0x024; // integer baud-rate divisor
static constexpr uint32_t UART_FBRD = 0x028; // fractional baud-rate divisor
static constexpr uint32_t UART_LCR = 0x02C;  // line control
static constexpr uint32_t UART_CR = 0x030;   // control register

static constexpr uint32_t FR_RXFE = (1u << 4); // receive FIFO empty
static constexpr uint32_t FR_TXFF = (1u << 5); // transmit FIFO full

void pl011_init(const Pl011& u, uint32_t baud) {
    mmio_write32(u.base + UART_CR, 0); // disable while configuring

    // Divisor = UARTCLK / (16 × baud), in 1/64ths: IBRD is the integer part,
    // FBRD the fraction (e.g. 24 MHz, 38400 baud: 39 + 4/64).
    uint32_t div64 = static_cast<uint32_t>((uint64_t(u.clock_hz) * 4 + baud / 2) / baud);
    mmio_write32(u.base + UART_IBRD, div64 >> 6);
    mmio_write32(u.base + UART_FBRD, div64 & 63);

    mmio_write32(u.base + UART_LCR, (3u << 5) | (1u << 4));            // 8N1, FIFOs on
    mmio_write32(u.base + UART_CR, (1u << 9) | (1u << 8) | (1u << 0)); // RX, TX, UART on
}

void pl011_putc(const Pl011& u, char c) {
    while (mmio_read32(u.base + UART_FR) & FR_TXFF) {
    }
    mmio_write32(u.base + UART_DR, static_cast<uint8_t>(c));
}

int pl011_getc(const Pl011& u) {
    if (mmio_read32(u.base + UART_FR) & FR_RXFE)
        return -1;
    return static_cast<int>(mmio_read32(u.base + UART_DR) & 0xFF);
}
