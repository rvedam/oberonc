#pragma once
// The bare-metal kernel runtime is compiled with -nostdinc++, which keeps the
// host's C++ library headers out (macOS SDK libc++ needs OS thread APIs that
// do not exist in a -ffreestanding build). CMakeLists.txt then defines
// OBERON_BARE_C_HEADERS, so this header uses clang's own freestanding C
// headers. Hosted builds (no macro) use the standard C++ headers.
#ifdef OBERON_BARE_C_HEADERS
#include <stdint.h>
#include <stddef.h>
#else
#include <cstdint>
#include <cstddef>
#endif
