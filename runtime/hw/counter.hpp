#pragma once

// Converting a free-running hardware counter (the generic timer, the TSC)
// to the milliseconds HAL_Time returns.

#include "compat_stdint.hpp"

// `count` ticks of a `hz` clock, in whole milliseconds; 0 if `hz` is 0
// (an unset frequency register must not fault). Exact for any frequency,
// and free of overflow for any count while hz < 1.8e16.
[[nodiscard]] constexpr uint64_t counter_to_ms(uint64_t count, uint64_t hz) {
    if (hz == 0)
        return 0;
    return count / hz * 1000 + count % hz * 1000 / hz;
}
