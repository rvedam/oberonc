# Plan: the same `ctest -L smoke` on Linux and macOS

Status: ✅ implemented and verified on Linux (2026-11-18); macOS verification pending. Tracked as item 6 of the "Next work tracker" in `compile-kernel-plan.md`.

## Goal

One build recipe and one test command on both hosts:

```bash
cmake -B build -DKERNEL_ARCH=x86_64     # or aarch64; same on Linux and macOS
cmake --build build -j
(cd build && ctest --output-on-failure)  # unit tests + boot smoke tests
```

## Decisions (made 2026-11-16 and 2026-11-18)

| Question | Choice |
|---|---|
| Restructuring | **A**: one generic kernel branch for `KERNEL_ARCH=x86_64\|aarch64`; `apple-*` kept as deprecated aliases; the legacy gcc/ld branches are removed |
| Toolchain policy | `llc` from the LLVM that oberonc links against; `clang`/`clang++`/`ld.lld`/`llvm-ar` from whichever LLVM is found first (oberonc's first) |
| Plan location | this file |
| Default `KERNEL_ARCH` | the host processor (`CMAKE_HOST_SYSTEM_PROCESSOR`: `arm64`/`aarch64` → `aarch64`, anything else → `x86_64`), detected on the first configure only |
| `OBERON_BUILD_ON_APPLE` | renamed to `OBERON_BARE_C_HEADERS` |
| Verification | the manual procedure below; no extra script |

## Today (HEAD da73e52)

`CMakeLists.txt` has three kernel branches:

| `KERNEL_ARCH` | Tools | Targets | Smoke tests |
|---|---|---|---|
| `x86_64` | host `cc`/`ld -m elf_x86_64`, hardcoded `llc-14` | Hello `kernel` only | none |
| `aarch64` | `aarch64-linux-gnu-{gcc,g++,ld}` (not installed on this host) | Hello `kernel` only | none |
| `apple-aarch64` / `apple-x86_64` | `${LLVM18_BIN}/{clang,clang++,ld.lld,llvm-ar,llc}`, `clang --target=<arch>-none-elf` | `kernel`, `kernel_runtime`, `project_oberon_kernel`, `run_*`, `update_smoke_reference` | yes |

So on Linux `ctest -L smoke` finds no tests. The apple branch has nothing Mac-specific except the default `LLVM18_BIN=/opt/homebrew/opt/llvm@18/bin`. With `-DLLVM18_BIN=/usr/lib/llvm-19/bin -DBARE_LD=/usr/bin/ld.lld-19` it already passes all 3 smoke tests per architecture on Linux (verified 2026-11-01).

## Changes

### 1. `CMakeLists.txt`

1. **`KERNEL_ARCH`** accepts `x86_64` and `aarch64`. `apple-x86_64`/`apple-aarch64` are mapped to them with a `DEPRECATION` message, so existing Mac build trees keep configuring. Any other value is still a `FATAL_ERROR`.
   - When `KERNEL_ARCH` is not given, it defaults to the host processor.
2. **The apple branch becomes the only branch** (`BARE_ARCH` = the normalized `KERNEL_ARCH`). The two legacy branches are deleted, including the host-gcc `oberon_runtime_bare`/`boot_bare` targets.
3. **Tool discovery.** Each tool stays a cache variable (`BARE_CC`, `BARE_CXX`, `BARE_LD`, `BARE_AR`, `BARE_LLC`) that the user can still override. It is now found with `find_program(... NAMES_PER_DIR)` instead of being built from `LLVM18_BIN`:
   - `BARE_LLC`: only oberonc's LLVM: `${LLVM_TOOLS_BINARY_DIR}/llc`, then `llc-${LLVM_VERSION_MAJOR}` on `PATH`. A newer `llc` is not used automatically.
   - `BARE_CC`, `BARE_CXX`, `BARE_LD`, `BARE_AR`: search, in order:
     1. `${LLVM18_BIN}` if the user set it (deprecated, kept for existing Mac trees)
     2. `${LLVM_TOOLS_BINARY_DIR}` (oberonc's LLVM)
     3. `/opt/homebrew/opt/llvm@N/bin` and `/usr/lib/llvm-N/bin`, newest N first
     4. suffixed names on `PATH` (`ld.lld-N`, `clang-N`, …), newest first, then the plain name
   - On this Linux host that gives `llc-14`, `clang`/`clang++`/`llvm-ar` 14 and `ld.lld` 19 (llvm-14 has no lld). On the Mac it gives the Homebrew LLVM 18 tools, the same as today.
4. **Missing tools stay non-fatal.** If any tool is missing, configure prints one message naming them, plus the cache variable to set for each. Then it skips the kernel, run and smoke targets, so the compiler and unit tests still build. QEMU and Python are reported the same way. If the smoke tests are skipped, the message says so. They are no longer silently missing.
5. **Rename the `OBERON_BUILD_ON_APPLE` macro.** `-nostdinc++` with C-style headers is now used on every host: it compiled fine with clang on Linux in the prototype. So I'd rename the macro to `OBERON_BARE_C_HEADERS`, and fix the comment in `runtime/compat_stdint.hpp` to match.

### 2. `build_kernel.sh`

- Drop the Linux-only path (`ld -m elf_x86_64`, `aarch64-linux-gnu-ld`, `CMakeFiles/boot_bare.dir/...`, the `llc-14` search). On every host:
  - read `KERNEL_ARCH`, `BARE_LLC` and `BARE_LD` from `CMakeCache.txt`
  - build `kernel_runtime`
  - link `boot.o` with `ld.lld`
  - pass `-mtriple=<arch>-none-elf` to `llc`
- Accept `apple-<arch>` in the cache as matching `--arch <arch>`.
- Keep the GRUB ISO step for x86_64 on Linux. Only the tools that produce the ELF change: the multiboot2 header lives in `boot.S` and is not affected.
- Update the help text and the requirements comment.

### 3. Documentation

- `CLAUDE.md`: one "Bootable images" build section for both hosts, with the tool overrides and the new `ctest` usage. Remove the legacy Linux `AARCH64_CXX`/`llc-14` instructions.
- `compile-kernel-plan.md`: item 6 → ✅ when done (pointing here). Also record the `-lm` fix (the D item from the backlog review) as done.
- `Apple-Silicon-migration-plan.md` is a historical record. It stays unchanged.

## Out of scope

- The other backlog bugs: A (type CASE on an imported variable), B (stack guard), C (RAM-disk size).
- Re-verifying the Bug 9 fix with LLVM 18. You'll do that on the Mac, using the same commands.

## Verification

CMake changes can't be unit tested, so this is the manual check (approved 2026-11-18):

**Linux (this host):**
1. `cmake -B build -DKERNEL_ARCH=x86_64` (this reconfigures the existing `build/`). Check that configure reports the tools it found.
2. `cmake --build build -j && (cd build && ctest --output-on-failure)`: 129 unit tests (83 + 46) plus 3 smoke tests pass.
3. Same for `-DKERNEL_ARCH=aarch64` in a second tree (`build_aarch64/`).
4. The smoke tests now use `llc-14`, while the earlier prototype used `llc-19`. The PO desktop must still match `tests/smoke/po_desktop.png` pixel for pixel on both architectures.
5. Configure a scratch tree with `-DBARE_LD=/nonexistent`. The message must name `BARE_LD`, and `ctest -N` must list the unit tests but no smoke tests.
6. Configure a scratch tree with `-DKERNEL_ARCH=apple-x86_64`. It must show the deprecation message and behave like `x86_64`.
7. `./build_kernel.sh --elf tests/Hello.Mod` and `--arch aarch64 -B build_aarch64 --elf …` both link. QEMU boots the result and prints "Hello, World!".

**macOS (you):**
1. Your existing `build/` tree (`apple-aarch64`) still configures and passes, with the deprecation message.
2. A fresh `cmake -B build -DKERNEL_ARCH=aarch64` and `-DKERNEL_ARCH=x86_64` pass the same `ctest`. That also re-verifies the Bug 9 fix with LLVM 18.

## Code review (2026-11-18)

`/code-review` found 9 issues. Fixed before committing: the `oberonc` driver's own link step lacked `-lm` (the tests linked differently from the driver); a stale cached `BARE_LLC`; a spurious `LLVM18_BIN` deprecation warning in old Mac trees; tool overrides given as program names; and two `build_kernel.sh` error paths. Two findings went to the backlog (item 8 of the tracker in `compile-kernel-plan.md`), together with the CMake best-practices audit. One finding was by design: plain `ctest` now includes the smoke tests on Linux too (`ctest -LE smoke` skips them).

## Commits

Each one goes to you for review before committing:

1. `style: apply clang-format to src/main.cpp and tests/test_run.cpp` (formatting only, verified as in `d81164f`)
2. `fix: link Oberon programs with -lm on Linux`: `src/link.{hpp,cpp}`, `src/main.cpp`, `tests/test_run.cpp`, `CMakeLists.txt` (`LIB_SOURCES` only)
3. `build: one kernel toolchain branch for Linux and macOS`: `CMakeLists.txt`, `build_kernel.sh`, `runtime/compat_stdint.hpp`
4. `docs: kernel build instructions for both hosts; close tracker item 6`: `CLAUDE.md`, `compile-kernel-plan.md`, this file
5. Then the CMake audit fixes C1–C4 (tracker item 8), separately reviewed
