#pragma once
// The host link step for an Oberon program. The compiler driver and the
// execution tests both use it, so the tests link exactly as oberonc does.

#include <span>
#include <string>
#include <string_view>

// Returns the shell command that links `objFiles` with the hosted runtime
// library `runtimeLib` into the executable `exeOut`.
std::string linkCommand(std::span<const std::string> objFiles, std::string_view runtimeLib,
                        std::string_view exeOut);
