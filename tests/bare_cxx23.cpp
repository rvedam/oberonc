// Compiled by the bare_cxx_standard test with BARE_CXX and BARE_CXXFLAGS
// (CMakeLists.txt): the bare-metal runtime is built as C++23, with the
// freestanding headers it actually uses.
#include "compat_stdint.hpp"

static_assert(__cplusplus >= 202302L, "the bare-metal runtime must be built as C++23");

// A C++23 language feature that clang 17 and older reject.
struct Probe {
    int v;
    int get(this const Probe& self) {
        return self.v;
    }
};
