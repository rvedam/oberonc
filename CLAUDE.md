# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Commands

```bash
# Configure (first time or after CMakeLists.txt changes). KERNEL_ARCH
# (x86_64 or aarch64) defaults to the host processor; the same on Linux and macOS
cmake -B build -DCMAKE_BUILD_TYPE=Debug

# Build everything (compiler + tests)
cmake --build build -j$(nproc)

# Run the compiler on an Oberon source file
./build/oberonc tests/Hello.Mod

# Run all tests
./build/oberonc_tests

# Run a specific test by name
./build/oberonc_tests "Lexer: nested comments are handled"

# Run a test tag group
./build/oberonc_tests "[lexer]"
./build/oberonc_tests "[parser]"

# Build with AddressSanitizer
cmake -B build -DENABLE_ASAN=ON && cmake --build build -j$(nproc)

# Build with source-based coverage (clang); each test process writes
# build/coverage/<pid>.profraw (merge with llvm-profdata, report with llvm-cov)
cmake -B build -DENABLE_COVERAGE=ON && cmake --build build -j$(nproc)

# Host unit tests for the bare-metal runtime (input core, serial keyboard, RAM disk, framebuffer, hardware description and DMA, mkpodisk)
./build/oberonc_runtime_tests

# Tests for the clang-format pre-commit hook
(cd build && ctest -L hooks --output-on-failure)

# Build-configuration tests: configure refuses an LLVM < 18 and compilers without C++23,
# checks that the kernel tools are oberonc's LLVM version, and reports std::views::enumerate
(cd build && ctest -L build --output-on-failure)
```

**Language and LLVM.** Everything is C++23 (`-std=c++23`, no GNU extensions), including the bare-metal runtime. oberonc needs LLVM 18 or newer: configure searches LLVM 22 down to 18 (Homebrew `llvm@N`, Debian/Ubuntu `/usr/lib/llvm-N`, then Homebrew's unversioned `llvm`), or takes `-DLLVM_DIR=`, and stops with an error for an older one. Configure also compiles a small C++23 test file with the host compiler (`tests/host_cxx23.cpp`; failure stops configure) and with `BARE_CXX` (`tests/bare_cxx23.cpp`; failure leaves the kernel out). A build tree configured before this keeps LLVM 14 in its cache: reconfigure with `-ULLVM_DIR -UBARE_CC -UBARE_CXX -UBARE_LD -UBARE_AR`, or use a fresh build directory.

Catch2 v3 is fetched automatically by CMake via `FetchContent` on first configure (requires internet access).

## Architecture

The project implements a **recursive-descent LL(1) parser** for the **Oberon-07** language (Niklaus Wirth, 2016 revision). The pipeline is: source text → Lexer → token stream → Parser → AST.

### Source files (`src/`)

| File | Role |
|---|---|
| `token.hpp` | `TokenKind` enum + `Token` struct + `SourceLoc`. `tokenKindName()` is defined in `lexer.cpp`. |
| `lexer.hpp/cpp` | Hand-written lexer. Produces one `Token` per `next()` call. Handles nested `(* ... *)` comments, decimal and hex integers, real literals with scale factors, string literals (`"..."` and `0DX`-style char constants). |
| `ast.hpp` | All AST node types. Uses `std::unique_ptr` for ownership, `std::variant<FieldSelector, IndexSelector, DerefSelector, TypeGuardSelector>` for selectors. |
| `parser.hpp/cpp` | Recursive descent parser. One `parse*()` method per grammar production. Maintains a single lookahead token (`cur_`). Throws `ParseError` on syntax errors. |
| `main.cpp` | CLI entry point: reads a file, runs Lexer+Parser, then `CodeGen`. Writes LLVM IR with `--emit-llvm`; otherwise writes an object file, compiles the imported user modules it finds next to the source, and links an executable with the host runtime (`link.hpp`). |

### Key design decisions

**qualident vs field selector ambiguity**: Per the Oberon-07 grammar, `r.x` is parsed as `qualident(module="r", ident="x")` — a two-part qualified name with no selectors. Whether `r` refers to an imported module or a record variable is resolved in semantic analysis, not during parsing. Any `.` after the qualident is a `FieldSelector`: the `.x` in `p^.x`, `a[i].x` and `v(T).x`, and the `.y` in `r.x.y`.

**Type guard selector `(T)`**: The grammar allows `selector = "(" qualident ")"` inside a designator, which conflicts with `ActualParameters`. `parseDesignator` stops at `(` without consuming it. The caller (`parseFactor` / `parseStatement`) parses `( ... )` as `ActualParameters`, then decides with the one lookahead token: if the only argument is a plain qualident and the next token is `.`, `[`, `^` or `(` (in `parseStatement` also `:=`), it becomes a `TypeGuardSelector`. Otherwise it stays as arguments, so a trailing guard such as `a := v(T)` looks like a call in the AST; codegen recognises it with `typeGuardOf()`.

**Linux host compiler**: GCC 14.2 (Debian 13) with libstdc++ 14, built as C++23 (`__cplusplus == 202302L`). It has `<expected>`, `<print>`, `std::views::enumerate`/`zip`, `std::ranges::to`/`fold_left`/`contains` and deducing `this`, but **not `<mdspan>`** (GCC 15). The Mac's libc++ (AppleClang 21, LLVM 19) lacks `std::views::enumerate`, so the code does not use it: index loops use `std::views::zip(std::views::iota(0uz), r)`. Configure reports whether the host's library has it (`std::views::enumerate: available` / `not available`); check that line with each new compiler. It links LLVM 19 (`/usr/lib/llvm-19`).

### Grammar reference

The full Oberon-07 EBNF is in the Appendix of the official language report: `Oberon07.Report.pdf` (Niklaus Wirth, ETH Zurich). The key productions the parser implements are: `module`, `DeclarationSequence`, `ProcedureDeclaration`, `statement`, `expression`, `designator`, `type`.

## Bootable images (freestanding runtime)

The `runtime/` directory contains a bare-metal runtime that replaces `liboberon_runtime.a` for freestanding targets (no OS, no libc).

### Architecture

| Path | Role |
|---|---|
| `runtime/oberon_runtime_bare.cpp` | Implements `Out_*`, `In_*`, `Oberon_NEW`, `memcpy`/`memset`, `floor` via `hal_*` calls; 16 MiB bump-allocator heap in BSS |
| `runtime/framebuffer.cpp` | Shared 1bpp Project Oberon shadow frame buffer (`HAL_FramebufferBase`) and `fb_expand_xrgb` (y-flipped, incremental) |
| `runtime/input/input_core.cpp` | Input core: `HAL_Mouse` (RISC5 mouse word, pointer state, periodic display flush) and `HAL_Keyboard` (PS/2 scan-code FIFO), fed by the board's input drivers (`input/input.hpp`; design in `input-drivers-plan.md`) |
| `runtime/drivers/driver.hpp`, `runtime/drivers/serial_keyboard.cpp` | `InputDriver` interface (probe/init/poll); serial console → PS/2 keyboard bridge, the first driver |
| `runtime/storage/ramdisk.cpp` | RAM-disk sectors (`HAL_ReadSector`/`HAL_WriteSector`) over the embedded file-system image |
| `runtime/po_disk_image.S` + `tools/mkpodisk.py` | Builds a Project Oberon file-system image (font + System.Tool) and embeds it in `.data` |
| `runtime/hal.hpp`, `runtime/hal_init.cpp` | HAL contract (each function names the layer that implements it); `hal_init` = `arch_init` → `board_init` → `input_init` |
| `runtime/arch/<arch>/` | CPU only (`arch/arch.hpp`): `boot.S` (entry, CPU mode, MMU on, stack, BSS), `cpu.cpp` (FPU, `hal_halt`, exception report), `arch_io.hpp` (MMIO, barriers, port I/O, counters) |
| `runtime/arch/x86_64/boot.S` | Multiboot2/PVH entry, 32→64 mode switch, identity-maps the first 4 GiB with 2 MiB pages, 32-gate IDT |
| `runtime/arch/aarch64/boot.S` | Drops from EL2→EL1, installs exception vectors, enables the MMU with the board's `_page_table`, zeroes BSS |
| `runtime/board/<board>/` | Every device (`board/board.hpp`): `board.cmake` (arch, sources, QEMU args), `kernel.ld`, `board.cpp` (console, timer, display, input-driver table). Boards: `qemu-virt` (aarch64; PL011, generic timer, ramfb; `memory_map.S`, loads at 0x40080000), `pc` (x86_64; COM1 + VGA text, PIT-calibrated TSC, Bochs VBE; loads at 0x100000) |
| `runtime/hw/` | Platform services (`hw/hw.hpp`): `hw_find` over the board's static device table, `map_mmio` (checked against the board's device windows), DMA buses (`DmaBus`, `dma_bus_address`, `dma_alloc`, cache syncs) |
| `runtime/drivers/` | Reusable drivers: `uart/pl011`, `uart/ns16550`, `display/ramfb`, `display/bochs_vbe`, `display/vga_text`, and the input drivers |

Boot sequence in both architectures: `_start` → `hal_init()` → `oberon_main()` → `hal_halt()`. The board comes from `-DKERNEL_BOARD=` (empty: `qemu-virt` for aarch64, `pc` for x86_64); adding a board means adding a `runtime/board/<board>/` directory.

### CMake targets

Select the kernel architecture at configure time with `-DKERNEL_ARCH=x86_64|aarch64`. On the first configure it defaults to the host processor (`aarch64` on Apple Silicon). Use one build tree per architecture. The same commands work on Linux and macOS:

```bash
cmake -B build         -DKERNEL_ARCH=aarch64   # → build/project_oberon_aarch64.elf
cmake -B build_x86_64  -DKERNEL_ARCH=x86_64    # → build_x86_64/project_oberon_x86_64.elf
cmake --build build --target kernel                  # Hello World → build/kernel_<arch>.elf
cmake --build build --target project_oberon_kernel   # full 14-module Project Oberon (--int32)
cmake --build build --target run_project_oberon      # add -DKERNEL_QEMU_DISPLAY=cocoa for a window
(cd build && ctest --output-on-failure)              # unit tests + boot smoke tests
(cd build && ctest -L smoke --output-on-failure)     # boot smoke tests only (builds the kernels first)
(cd build && ctest -LE smoke -j8)                    # unit tests only (skip the QEMU boots)
```

`apple-aarch64`/`apple-x86_64` still work as deprecated aliases of `aarch64`/`x86_64`.

**Toolchain.** All kernel code is cross-compiled with `clang --target=<arch>-none-elf`, Oberon IR goes through `llc -mtriple=<arch>-none-elf`, and the ELF is linked with `ld.lld`. CMake finds the tools and prints them at configure time:
- `llc` comes from the LLVM oberonc links against (`LLVM_TOOLS_BINARY_DIR`, else `llc-<major>`), so it can always read oberonc's IR.
- `clang`, `clang++`, `ld.lld` and `llvm-ar` should be oberonc's LLVM version. They are searched in oberonc's own LLVM, then Homebrew `llvm@N` and `lld@N` (Homebrew ships `ld.lld` separately from LLVM 19 on: `brew install lld@19`) and Debian/Ubuntu `/usr/lib/llvm-N`, oberonc's version first and then the others newest first, then `-N`-suffixed names on `PATH`, all for LLVM 22 down to 18. Configure prints `Bare-metal kernel tools: LLVM N, the same as oberonc` when all five tools match, and a warning naming each tool from another LLVM version (the kernel targets stay). `clang++` must be clang 18 or newer (the runtime is C++23); an older one, usually left in the cache of an old build tree, is reported at configure time like a missing tool.
- Override any of them with `-DBARE_CC=`, `-DBARE_CXX=`, `-DBARE_LD=`, `-DBARE_AR=` or `-DBARE_LLC=`, and QEMU with `-DQEMU_BIN_<arch>=`. The value can be a full path or a program name on `PATH` (`-DBARE_LD=ld.lld-19`).
- An automatically found `llc` is looked up again on every configure, so it follows oberonc to a new LLVM. A `-DBARE_LLC=` override is kept, with a warning if its LLVM version differs from oberonc's; `-UBARE_LLC` goes back to automatic.

If a tool, Python 3 or QEMU is missing, configure prints a warning naming it. The kernel targets (or just the `run_*` targets and smoke tests, when only QEMU is missing) are then left out. The compiler and unit tests always build.

Boot smoke tests (`tests/smoke/boot_smoke.py`, CTest label `smoke`) boot each kernel headless under QEMU. The Hello kernel must print "Hello, World!" on serial, and the Project Oberon desktop must match `tests/smoke/po_desktop.png` pixel for pixel. Both architectures render the same image. A CPU exception report, or QEMU exiting (an x86 triple fault), fails the test; the serial log and last screen are saved to `<build>/smoke/`. After an intended change to the desktop, run `cmake --build build --target update_smoke_reference` and review the new PNG before committing it.

**CI.** `.github/workflows/ci.yml` runs on every push to `master` and every pull request: configure, build and the full `ctest` (smoke tests included) on Debian 13 (a `debian:trixie` container: GCC 14, LLVM 19) and on macOS (`macos-26`: AppleClang, Homebrew `llvm@19`, `lld@19`, `qemu`), each for both kernel architectures, plus a clang-format 19 check of every C++ file. A failed run keeps `build/smoke/` as an artifact.

`build_kernel.sh` compiles arbitrary `.Mod` files into a kernel with the same tools, which it reads from the build tree's `CMakeCache.txt`. It can also build a GRUB ISO for x86_64 on Linux: `./build_kernel.sh --help`.

### Running with QEMU

```bash
# x86-64: serial output on stdio; PVH note for QEMU -kernel direct boot
qemu-system-x86_64 -kernel build/kernel_x86_64.elf \
    -serial stdio -display none -no-reboot

# AArch64: QEMU virt machine; PL011 UART on stdio
qemu-system-aarch64 -M virt -cpu cortex-a57 \
    -kernel build/kernel_aarch64.elf \
    -serial stdio -display none -no-reboot
```

### Compile flags

| Flag | Reason |
|---|---|
| `-ffreestanding` | No implicit libc; disables built-ins that assume OS |
| `-mno-red-zone` | x86-64 only; interrupt handlers may clobber the red zone |
| `-O2` | Required for FPU-safe code generation in the bare runtime |

### Adding a new Oberon module to the kernel

The quickest way is `./build_kernel.sh [-a aarch64] [-B <build dir>] --elf MyMod.Mod [Dep.Mod ...]`. It does these steps:

1. Compile the `.Mod` file to LLVM IR: `./build/oberonc --emit-llvm MyMod.Mod -o MyMod.ll` (dependency modules with `--init-only`)
2. Assemble to an object with the build tree's `llc` (`BARE_LLC` in `CMakeCache.txt`): `llc --march=x86-64 -mtriple=x86_64-none-elf --filetype=obj MyMod.ll -o MyMod.o` (or `--march=aarch64 -mtriple=aarch64-none-elf`)
3. Link with `ld.lld` (`BARE_LD`): `ld.lld -T runtime/board/<board>/kernel.ld build/boot.o MyMod.o build/liboberon_runtime_bare.a -o MyMod.elf` (`cmake --build build --target kernel_runtime` builds `boot.o` and the runtime archive). To make it a permanent target, extend `CMakeLists.txt` instead.
4. Boot with QEMU as above.

 ## Build Quality
    - Always build with warnings-as-errors where feasible: `-Wall -Wextra -Wpedantic`
    - Fix all compiler warnings before considering a change complete
    - For LLVM-dependent code, suppress only warnings that are unavoidable due to LLVM API design (document why with a comment)

 ## Code Style
    - The only C++ style is the one `clang-format` produces with the repo's `.clang-format` (clang-format 19). Do not hand-format, and do not imitate the layout of older, unformatted code (one-line `if` bodies, aligned declarations).
    - Run clang-format 19 (`clang-format -i`) on every C++ file you create or edit before asking for review, so the reviewed diff is the committed diff. On macOS it is `/opt/homebrew/opt/llvm@19/bin/clang-format` (`brew install llvm@19`; the `clang-format` on `PATH` may be another version), on Debian/Ubuntu `clang-format-19`.
    - The pre-commit hook (`.githooks/pre-commit`, versioned) does the same on commit and must never be bypassed with `--no-verify`. Enable it once per clone with `git config core.hooksPath .githooks`; CMake warns at configure time until it is. It stops the commit if it finds no clang-format 19 (set `CLANG_FORMAT=<path>` to choose one), and refuses staged C++ files that also have unstaged changes. Its tests: `tests/hooks/test_pre_commit.sh` (CTest label `hooks`).
    - If touching a file that was never formatted would reformat the whole file, make a separate formatting-only `style:` commit first, verified to change whitespace only and to build and test the same as its parent.

