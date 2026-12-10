// Compiled by CMakeLists.txt at configure time with CMAKE_CXX_COMPILER and the
// project's standard settings (C++23, no extensions): a compiler that fails it
// stops configure before the build system is generated. CMake picking a C++23
// flag (clang 14 gets -std=c++2b) does not mean the compiler implements C++23.

static_assert(__cplusplus >= 202302L, "the host code must be built as C++23");

// GCC and clang define __STRICT_ANSI__ for -std=c++NN, not -std=gnu++NN.
#ifndef __STRICT_ANSI__
#error "the host code must be built without GNU extensions (-std=c++23)"
#endif

// A C++23 language feature that clang 17 and older reject.
struct Probe {
    int v;
    int get(this const Probe& self) {
        return self.v;
    }
};

int main() {
    return Probe{0}.get();
}
