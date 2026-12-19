// Compiled by CMakeLists.txt at configure time, only to report whether the
// host's standard library has std::views::enumerate (C++23). GCC 14's
// libstdc++ has it; libc++ 19 and AppleClang 21 do not, so the code does not
// use it (cpp23-plan.md) until every host compiler has it.

#include <ranges>
#include <vector>

int main() {
    int sum = 0;
    for (auto [i, x] : std::views::enumerate(std::vector{1, 2})) {
        sum += static_cast<int>(i) * x;
    }
    return sum == 2 ? 0 : 1;
}
