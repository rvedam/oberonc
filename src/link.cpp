#include "link.hpp"

namespace {
std::string quoted(std::string_view s) {
    return "\"" + std::string(s) + "\"";
}
} // namespace

std::string linkCommand(std::span<const std::string> objFiles, std::string_view runtimeLib,
                        std::string_view exeOut) {
    std::string cmd = "cc";
    for (const auto& f : objFiles)
        cmd += " " + quoted(f);
    // -lm: FLOOR lowers to llvm.floor, i.e. a call to floor/floorf. On Linux
    // they are in a separate libm; on macOS -lm resolves to libSystem.
    cmd += " " + quoted(runtimeLib) + " -lm -o " + quoted(exeOut);
    return cmd;
}
