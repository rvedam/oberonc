// Board: PC (x86_64), as QEMU's default machine with `-vga std`.
//
//   console  COM1 16550 UART (0x3F8), 38400 baud 8N1, mirrored to VGA text
//   timer    the TSC, calibrated once against the PIT (1.193182 MHz)
//   display  Bochs VBE, linear frame buffer from PCI BAR 0 of 1234:1111
//   input    serial keyboard bridge

#include "arch_io.hpp"
#include "board/board.hpp"
#include "drivers/display/bochs_vbe.hpp"
#include "drivers/display/vga_text.hpp"
#include "drivers/driver.hpp"
#include "drivers/uart/ns16550.hpp"
#include "hal.hpp"
#include "hw/hw.hpp"

// ---------------------------------------------------------------------------
// Hardware description (the fixed ISA devices; PCI devices are found by
// scanning, in phase 3 by the PCI bus driver)
// ---------------------------------------------------------------------------

// COM1, also the boot console (below).
static constexpr uint16_t COM1_PORT = 0x3F8;
static constexpr uint32_t COM1_CLOCK_HZ = 1843200;

static const HwDevice devices[] = {
    {.compatible = "ns16550a",
     .space = HwSpace::IoPort,
     .base = COM1_PORT,
     .size = 8,
     .clock_hz = COM1_CLOCK_HZ},
    {.compatible = "pc,vga-text", .space = HwSpace::Mmio, .base = 0xB8000, .size = 80 * 25 * 2},
    {.compatible = "qemu,bochs-vbe-dispi", .space = HwSpace::IoPort, .base = 0x1CE, .size = 2},
};

HwDeviceTable board_hw_devices() {
    return {devices, sizeof devices / sizeof devices[0]};
}

// boot.S identity-maps the first 4 GiB. Devices live in the legacy video
// window and in the PCI hole, which starts where RAM below 4 GiB ends: at
// 0xC0000000 under QEMU's firmware, but as low as the RAM size on real
// chipsets. Until the boot memory map (E820/PVH) is read, everything above
// the kernel image (kernel.ld's _bss_end) counts as the hole.
extern "C" char _bss_end[];

MmioWindowTable board_mmio_windows() {
    constexpr uint64_t FOUR_GIB = 0x100000000ULL;
    constexpr uint64_t PAGE_2M = 0x200000;
    uint64_t hole = (reinterpret_cast<uintptr_t>(_bss_end) + PAGE_2M - 1) & ~(PAGE_2M - 1);
    // Filled on each call: the freestanding runtime runs no static constructors.
    static MmioWindow windows[2];
    windows[0] = {.base = 0x000A0000, .size = 0x00060000};
    windows[1] = {.base = hole, .size = FOUR_GIB - hole};
    return {windows, 2};
}

// Boot console: COM1 at its fixed port (the firmware has set it up), so an
// exception before board_init can still be reported. board_init then sets
// it up from the description.
static Ns16550Port com1 = {.port = COM1_PORT, .clock_hz = COM1_CLOCK_HZ};

// ---------------------------------------------------------------------------
// PCI config-space access (CAM I/O mechanism, ports 0xCF8 / 0xCFC)
// ---------------------------------------------------------------------------

static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t reg) {
    uint32_t addr = (uint32_t(1) << 31) | (uint32_t(bus) << 16) | (uint32_t(dev) << 11) |
                    (uint32_t(func) << 8) | (reg & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}

// Scan all PCI functions on bus 0 for a device matching vendor:device.
// Returns the value of BAR0 (bits 31..4 = base address) or 0 if not found.
static uint32_t pci_find_bar0(uint16_t vendor, uint16_t device) {
    for (uint8_t dev = 0; dev < 32; ++dev) {
        uint32_t id = pci_read32(0, dev, 0, 0x00);
        if ((id & 0xFFFF) == vendor && ((id >> 16) & 0xFFFF) == device)
            return pci_read32(0, dev, 0, 0x10) & ~uint32_t(0xF); // BAR0, strip flags
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Timer: the TSC, calibrated once against the PIT
// ---------------------------------------------------------------------------

static uint64_t tsc_per_ms = 1;
static uint64_t tsc_boot; // TSC at timer_init: HAL_Time's zero

static uint16_t pit_read() {
    outb(0x43, 0x00); // latch channel 0
    uint8_t lo = inb(0x40), hi = inb(0x40);
    return static_cast<uint16_t>(lo | (hi << 8));
}

static void timer_init() {
    outb(0x43, 0x34); // channel 0, lo/hi byte, mode 2
    outb(0x40, 0x00);
    outb(0x40, 0x00); // reload 65536 (~55 ms period)
    // Count 11932 PIT ticks (10 ms) while watching the TSC; the counter runs
    // down, so elapsed ticks are (previous - current) mod 65536. A PIT that
    // never counts (absent or gated off) must not hang the boot: give up
    // after MAX_POLLS reads (each is ~1 µs of port I/O, so ~1 s) and assume
    // a 1 GHz TSC.
    constexpr uint32_t TICKS = 11932;
    constexpr uint32_t MAX_POLLS = 1000000;
    uint16_t prev = pit_read();
    uint32_t elapsed = 0;
    uint64_t t0 = rdtsc();
    for (uint32_t polls = 0; elapsed < TICKS && polls < MAX_POLLS; ++polls) {
        uint16_t now = pit_read();
        elapsed += static_cast<uint16_t>(prev - now);
        prev = now;
    }
    uint64_t t1 = rdtsc();
    tsc_boot = t1;
    if (elapsed < TICKS) {
        hal_puts("[timer: PIT not counting; assuming a 1 GHz TSC]\n");
        tsc_per_ms = 1000000;
        return;
    }
    tsc_per_ms = (t1 - t0) * 1193182 / (uint64_t(elapsed) * 1000);
    if (tsc_per_ms == 0)
        tsc_per_ms = 1;
}

int64_t HAL_Time() {
    return static_cast<int64_t>((rdtsc() - tsc_boot) / tsc_per_ms);
}

// ---------------------------------------------------------------------------
// Board set-up and the console
// ---------------------------------------------------------------------------

// Serial only: the VBE report is not mirrored to the VGA text screen.
static void serial_puts(const char* s) {
    while (*s)
        ns16550_putc(com1, *s++);
}

static void serial_put_hex32(uint32_t v) {
    serial_puts("0x");
    for (int i = 28; i >= 0; i -= 4) {
        uint8_t n = (v >> i) & 0xF;
        ns16550_putc(com1, static_cast<char>(n < 10 ? '0' + n : 'A' + n - 10));
    }
}

void board_init() {
    // Without the console there is nowhere to report a failure: stop.
    const HwDevice* u = hw_find("ns16550a");
    if (u == nullptr)
        hal_halt();
    com1 = {.port = static_cast<uint16_t>(hw_map(*u)), .clock_hz = u->clock_hz};
    ns16550_init(com1, 38400);
    if (const HwDevice* vga = hw_find("pc,vga-text"))
        vga_text_init(hw_map(*vga));
    timer_init();
    const HwDevice* vbe = hw_find("qemu,bochs-vbe-dispi");
    uint16_t vbe_port = vbe ? static_cast<uint16_t>(hw_map(*vbe)) : 0;
    uint32_t lfb = vbe && bochs_vbe_present(vbe_port) ? pci_find_bar0(0x1234, 0x1111) : 0;
    uintptr_t lfb_cpu = lfb ? map_mmio(lfb, uint64_t(FB_W) * FB_H * 4) : 0;
    if (lfb_cpu != 0 && bochs_vbe_init(vbe_port, lfb_cpu)) {
        serial_puts("[VBE:");
        serial_put_hex32(lfb);
        serial_puts("]\n");
    } else {
        serial_puts("[VBE:none]\n");
    }
}

void hal_putc(char c) {
    vga_text_putc(c);
    ns16550_putc(com1, c);
}

int hal_getc() {
    return ns16550_getc(com1);
}

void hal_display_flush() {
    bochs_vbe_flush();
}

static const InputDriver* const input_drivers[] = {&serial_keyboard_driver};

InputDriverTable board_input_drivers() {
    return {input_drivers, sizeof input_drivers / sizeof input_drivers[0]};
}
