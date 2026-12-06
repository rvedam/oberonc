# Input drivers: architecture and plan (tracker item 2)

Status: design agreed 2026-12-06; implementation not started.

## Goal

Give the bare-metal kernel a real pointing device, through a driver
architecture that serves three kinds of machine without being redesigned:

| Target | When | Pointer device | Keyboard device |
|---|---|---|---|
| QEMU `virt`, aarch64 (today's test machine) | now | virtio-tablet (virtio-mmio) | serial bridge; later virtio-keyboard |
| QEMU / a real VM, x86_64 | now; a VM with a disk image once the file system exists (item 4) | virtio-tablet (virtio-pci) | serial bridge; later virtio-keyboard |
| Raspberry Pi 1 Model B+ (BCM2835, ARMv6, **32-bit**) | long term, after a stable v1 and a 32-bit ARM backend | USB HID mouse via the DWC2 host controller and the LAN9514 hub | USB HID keyboard, same path |
| Newer Raspberry Pis (see below) | any time after | USB HID via DWC2 or xHCI | USB HID |

The Raspberry Pi family is what shapes the design. Every model must be
reachable by adding implementations (an architecture, a board, drivers),
never by changing an interface or an existing driver:

| Model | SoC / CPU | Architecture | USB host for HID | Device addresses |
|---|---|---|---|---|
| Pi 1 B+, Zero | BCM2835, ARM1176 | arm32 (ARMv6) | DWC2 (+ LAN9514 hub on the B+) | 32-bit |
| Pi 2 v1.1 | BCM2836, Cortex-A7 | arm32 (ARMv7) | DWC2 + LAN9514 hub | 32-bit |
| Pi 3 / 3B+ / Zero 2 W | BCM2837 / BCM2710, Cortex-A53 | aarch64 | DWC2 (+ LAN9514 / LAN7515 hub) | 32-bit |
| Pi 4 / Pi 400 | BCM2711, Cortex-A72 | aarch64 | xHCI (VL805, behind PCIe) | 0xFE000000, PCIe windows |
| Pi 5 | BCM2712, Cortex-A76 | aarch64 | xHCI in RP1, behind PCIe | above 4 GiB |

What the family requires of the interfaces:
- 32-bit and 64-bit CPUs, and ARMv6 next to ARMv7/v8 barriers.
- Caches that DMA does not see, and DMA address views that differ per bus
  (legacy peripherals vs PCIe on the Pi 4), with address limits.
- Devices above 4 GiB (Pi 5), so device memory is mapped on request.
- Two USB host controllers (DWC2, xHCI) under one USB core, with hubs.
- PCIe host bridges that only our code brings up (Pi 4).
- Different UARTs, timers, interrupt controllers and load addresses on
  boards of the same architecture.

## Layers

```
 Oberon (Input.Mod)        HAL_Mouse() → RISC5 mouse word    HAL_Keyboard() → PS/2 set-2 codes
                           (unchanged contract: i64 values, see src/codegen.cpp "HAL")
 ──────────────────────────────────────────────────────────────────────────────────────────
 1. Input core (shared)    runtime/input/input_core.{hpp,cpp}
                           pointer state x, y, buttons; key-code FIFO; display-flush throttle
 ──────────────────────────────────────────────────────────────────────────────────────────
 2. Driver interface       runtime/drivers/driver.hpp: InputDriver { name, probe, init, poll }
                           drivers only report events to the core
 ──────────────────────────────────────────────────────────────────────────────────────────
 3. Device-class drivers   virtio-input · serial keyboard bridge · (later) PS/2 i8042 ·
                           (Pi) USB HID boot protocol
 ──────────────────────────────────────────────────────────────────────────────────────────
 4. Transports / buses     virtio: mmio | pci        pci: enumeration
                           (Pi) USB core: enumeration, hub class; host controller: DWC2
 ──────────────────────────────────────────────────────────────────────────────────────────
 5. Platform services      per arch (CPU): MMIO access + barriers, port I/O (x86), cache
                           maintenance, MMU (map_mmio), exceptions
                           per board: hardware description, buses (DMA view, PCI host
                           bridges), console/display/timer/input drivers, load address
```

Each layer talks only to the one below it, through the interfaces named
here, so any layer can gain implementations without touching the others.

### 1. Input core

Moves the input half of `runtime/po_devices.cpp` into its own file and owns
everything Oberon sees, so no driver repeats it:

- `HAL_Mouse()`: calls `poll()` on the active drivers, keeps the 40 ms
  display flush, and packs the RISC5 word: x[9:0], y[21:12], keys[26:24],
  bit 28 = keyboard data ready.
- `HAL_Keyboard()`: pops the next PS/2 set-2 code from the FIFO (unchanged).
- Event API for drivers:
  - `input_pointer_abs(x, y, x_max, y_max)`: absolute devices (tablets,
    touch). The core scales to the 1024×768 screen.
  - `input_pointer_rel(dx, dy)`: relative devices (USB/PS/2 mice). The core
    accumulates and clamps.
  - `input_pointer_buttons(mask)`: `BTN_LEFT | BTN_MIDDLE | BTN_RIGHT`, mapped
    to Oberon's bits (2 = left, 1 = middle, 0 = right; to be confirmed against
    `Input.Mod`/`Oberon.Mod` with a test).
  - `input_key_codes(const uint8_t* codes, n)`: a whole press or release
    sequence in PS/2 set 2, Input.Mod's native format. A sequence is queued
    only when it fits, so a release is never lost (today's `poll_serial`
    rule). Drivers translate from their own codes (virtio/evdev key codes,
    USB HID usages) with tables; the serial bridge already produces set 2.
- The core flips y (Oberon's y = 0 is the bottom line) and clamps; drivers
  report in their device's own orientation and range.

All of this is plain C++ with no hardware access, so it is unit-tested on
the host like `tests/test_runtime.cpp` does today.

### 2. Driver interface

```cpp
struct InputDriver {
    const char* name;
    bool (*probe)();   // is the hardware there? no side effects beyond reads
    bool (*init)();    // set the device up; false = give up, try the next driver
    void (*poll)();    // read pending events, report them to the core
};
```

- Function-pointer tables, not virtual classes: no RTTI, works the same in
  C and in a minimal C++ runtime on any target.
- One driver may report both pointer and key events (virtio-input, PS/2,
  USB HID all can).
- Polling only for now. `HAL_Mouse` is called continuously by
  `Oberon.Loop`, which is fast enough for input. An interrupt-driven
  driver later only changes what its `poll()` does.

### 3. Device-class drivers

- **virtio-input** (`drivers/virtio/virtio_input.cpp`): one driver for any
  virtio input device (tablet, mouse, keyboard). Reads `EV_ABS`, `EV_REL`,
  `EV_KEY` events from the event queue; `EV_SYN` ends a batch. It uses only
  the virtio transport interface, so the same code runs over MMIO and PCI.
- **Serial keyboard bridge** (`drivers/serial_kbd.cpp`): today's
  serial → PS/2 translation, unchanged in behaviour, as a driver. It stays
  the fallback when no keyboard device is found.
- **PS/2 i8042** (optional, x86): not needed for the targets above (QEMU and
  VMs offer virtio), but cheap and testable in QEMU; a candidate if a real
  PC is ever a target.
- **USB HID boot protocol** (Pi, later): mouse and keyboard reports through
  the USB core's interface.

### 4. Transports and buses

- **virtio transport** (`drivers/virtio/virtio.hpp`): an interface for
  feature negotiation, device config reads, status, and virtqueue
  notification, with two implementations:
  - `transport_mmio.cpp`: virtio-mmio version 2, found by scanning the
    board's slot list (QEMU `virt`: 32 slots from 0x0a000000, 0x200 apart).
  - `transport_pci.cpp`: modern virtio-pci (capabilities, memory BARs), found
    by PCI enumeration.
  - Virtqueues (`virtqueue.cpp`) are shared and allocate their rings through
    the platform's DMA interface, giving the device bus addresses.
- **PCI** (`drivers/pci/pci.cpp`): bus enumeration and a BAR allocator over
  a **host-bridge interface** supplied by the board: config-space access,
  bring-up (link training, address windows) and the bridge's DMA view.
  Implementations: x86 port I/O (0xCF8/0xCFC; firmware has assigned BARs),
  ECAM (QEMU `virt`, if needed), Broadcom STB PCIe (Pi 4: nobody else brings
  the link up or assigns BARs, and the VL805 USB chip needs a firmware
  mailbox notification after reset). On the Pi 5 the firmware has already
  set up the link to RP1, so the board describes RP1's devices directly.
- **USB** (Pi, later): a **host-controller interface** with two
  implementations, DWC2 (Pi 1–3, Zero) and xHCI (Pi 4/5; also real x86
  machines, and QEMU's `qemu-xhci` on both architectures, which lets the
  xHCI path be built and tested early). Above it, one USB core
  (enumeration, descriptors, control/interrupt transfers), a hub class
  driver (LAN9514/LAN7515 on the B+ models, the xHCI root hubs) and the HID
  class driver. Same pattern as virtio: class drivers over a transport.

### 5. Platform services

The split rule: **the architecture owns the CPU, the board owns every
device.** QEMU `virt`, Pi 3, Pi 4 and Pi 5 are all aarch64 with different
UARTs, timers and load addresses, so nothing device-specific may live in
the architecture layer.

Per architecture (`runtime/arch/<arch>/`; `arm32` later covers ARMv6
and ARMv7 with a CPU-variant switch):

- `arch_io.hpp`: `mmio_read32/write32` (and 8/16), memory barriers (`dmb` on
  ARMv7+/ARMv8; the CP15 barrier operations on ARMv6), port I/O on x86.
- `map_mmio(phys, size)`: maps a device region (uncached, never executable)
  and returns its CPU address. Physical addresses are `uint64_t` everywhere,
  even on 32-bit CPUs (Pi 5 devices sit above 4 GiB; LPAE on ARMv7). The
  identity-mapped low memory of today's boards is one implementation, not an
  assumption drivers may make.
- Cache maintenance for DMA buffers: clean before a device reads, invalidate
  before the CPU reads (`arch_cache_clean`, `arch_cache_invalidate`), and
  `arch_virt_to_phys`.
- Exceptions, and later an interrupt-controller interface (BCM2835's own,
  BCM2836/7's local controller, the GIC-400 on Pi 4/5); polling until then.

Per board (`runtime/board/<board>/`):

- **Hardware description**, behind an interface: "find the device
  compatible with X; give its registers and the bus it sits on". The first
  implementation is a static table per board. A device-tree reader is a
  later implementation of the same interface: the Pi firmware and QEMU
  `virt` both pass a device tree at boot, so one image could then cover
  several Pi models.
- **Buses and their DMA view.** DMA address rules belong to the bus, not
  the board: each bus describes how a physical address becomes the address
  its devices use, the highest address they can reach, and whether DMA is
  cache-coherent. Examples: BCM2835–2837 legacy peripherals see RAM at an
  alias (+0x40000000 or +0xC0000000); on the Pi 4, PCIe devices use the
  inbound window instead, and some DMA engines reach only the first 1 GiB;
  x86 and QEMU use physical addresses, coherent. `dma_alloc(bus, size,
  align)` returns memory within that bus's limit, with its CPU pointer and
  its bus address; drivers program devices only with the bus address and
  call the cache operations only on non-coherent buses.
- PCI host bridges (see Transports), the console, display, timer and input
  drivers, and the ordered `InputDriver` table. At boot the core runs
  `probe()` then `init()` on each and keeps every one that succeeds (a
  tablet and a keyboard can be separate devices).
- The linker script and load address (QEMU `virt`: 0x40080000; the Pi
  firmware loads `kernel.img`/`kernel7.img`/`kernel8.img` at its own
  address per model).
- Boards: `qemu-virt` (aarch64), `pc` (x86_64); later `rpi1` (arm32,
  BCM2835), and `rpi3`, `rpi4`, `rpi5` (aarch64) whenever wanted.

The existing per-arch `hal.cpp` files are split along this rule: CPU-level
parts stay, device code (UART, timer, display) moves to the boards.

As built in phase 1 (`runtime/hw/hw.hpp`):

- `hw_find(compatible, index)` returns a `HwDevice` (device-tree
  `compatible` name, MMIO or I/O-port space, base, size, input clock, DMA
  bus) from the board's `board_hw_devices()` table (`hw/hw_static.cpp`);
  `hw_map(dev)` gives its CPU address.
- `map_mmio(phys, size)` (`hw/identity_map.cpp`) accepts only ranges inside
  one of the board's identity-mapped device windows (`board_mmio_windows()`);
  an architecture that maps on demand replaces that file.
- `DmaBus{bus_base, phys_base, size, coherent}`, with `dma_bus_address`,
  `dma_alloc` (a static pool) and `dma_sync_for_device`/`dma_sync_for_cpu`
  (`hw/dma.cpp`). ramfb hands fw_cfg only bus addresses.
- Drivers take their addresses and clocks from the description: `pl011`
  and `ns16550` derive their baud divisors from the UART clock.

### Build selection

- `KERNEL_BOARD` (CMake cache variable) chooses the board, defaulting from
  `KERNEL_ARCH` (`aarch64` → `qemu-virt`, `x86_64` → `pc`). The board decides
  which driver sources are compiled and linked, and its linker script.
- `KERNEL_INPUT_DRIVERS` (optional) trims the list, e.g. for a minimal image
  on real hardware.
- At run time, probing picks among the linked drivers, so one image works
  with and without a given device (e.g. x86 with or without a virtio-tablet).
- A future `KERNEL_ARCH=arm32` adds `arch/arm32/` and the `rpi1` board;
  no existing layer changes.

## Testing

- Host unit tests (`oberonc_runtime_tests`):
  - Input core: scaling, y flip, clamping, button mapping, key FIFO rules.
  - virtio-input event decoding against a fake transport and virtqueue.
  - Key-code translation tables (evdev → set 2, later HID → set 2).
- QEMU smoke tests (`ctest -L smoke`):
  - Boot with `-device virtio-tablet-device` (aarch64) /
    `virtio-tablet-pci` (x86_64); inject pointer moves and a drag through the
    monitor (QMP `input-send-event` or HMP `mouse_move`/`mouse_button`);
    compare the screen with a reference showing the moved pointer and a text
    selection.
  - Boot without the tablet: the kernel must still come up (probing finds
    nothing, the pointer stays put), so a missing device never hangs boot.
- Pi, later. QEMU 11 models `raspi0`, `raspi1ap` (BCM2835), `raspi2b`,
  `raspi3ap`, `raspi3b` and `raspi4b`. The DWC2 path is testable on the
  BCM2835–2837 machines, and the xHCI path with `qemu-xhci` on `virt` or
  x86. Real boards only: the onboard hubs (LAN9514/LAN7515), and, as far as
  we know, the Pi 4's PCIe link and VL805 (QEMU's `raspi4b` does not appear
  to model them).

## Phases

1. **Input core and driver interface.** Split the input core out of
   `po_devices.cpp`; turn the serial bridge into the first driver; board
   tables for `qemu-virt` and `pc`. No behaviour change: existing tests and
   smoke tests pass unchanged, plus host tests for the new core API.
2. **virtio on aarch64.** Platform `io.hpp` + DMA, virtqueues, virtio-mmio
   transport, virtio-input driver; smoke test with an injected drag.
3. **virtio on x86_64.** PCI enumeration (port I/O), virtio-pci transport;
   the same smoke test on x86_64.
4. **Keyboard through virtio-input** (optional): evdev → set 2 table, serial
   bridge as fallback.

Phase 1 also does the CPU/board split of today's `hal.cpp` files and
introduces `map_mmio`, the bus/DMA interface and the hardware-description
interface (static tables), since later phases build on them.

Later, separate tracker items: the 32-bit ARM backend and `arm32` platform;
the `rpi1` board (boot, UART, mailbox framebuffer, timer); the USB stack
(host-controller interface with DWC2 and xHCI, core, hub, HID); further
Pi boards (`rpi3`, `rpi4` with the Broadcom PCIe host bridge, `rpi5`); a
device-tree hardware description.

## Out of scope

- Interrupt-driven input (polling is enough; the interface allows it later).
- Mouse wheel / scrolling (Oberon has no wheel; can be mapped later).
- `Modules.Load` (item 3): clicking a command still fails until it is done;
  pointer movement, text selection, scrolling and viewer resizing work
  without it.
