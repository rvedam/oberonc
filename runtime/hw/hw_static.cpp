// Hardware description from the board's static table (board_hw_devices).
// A device-tree reader would be another implementation of hw_find.

#include "hw/hw.hpp"

static bool streq(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

const HwDevice* hw_find(const char* compatible, unsigned index) {
    HwDeviceTable t = board_hw_devices();
    for (unsigned i = 0; i < t.count; ++i)
        if (streq(t.devices[i].compatible, compatible) && index-- == 0)
            return &t.devices[i];
    return nullptr;
}

uintptr_t hw_map(const HwDevice& dev) {
    if (dev.space == HwSpace::IoPort)
        return static_cast<uintptr_t>(dev.base);
    return map_mmio(dev.base, dev.size);
}
