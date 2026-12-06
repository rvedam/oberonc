// QEMU ramfb display through fw_cfg DMA. See ramfb.hpp.
//
// fw_cfg's MMIO registers: selector at +8, DMA address at +16. Its registers
// and all DMA structures are big-endian.

#include "drivers/display/ramfb.hpp"

#include "arch_io.hpp"
#include "hal.hpp"

static constexpr uint16_t FW_CFG_FILE_DIR = 0x19;
static constexpr uint32_t DMA_CTL_ERROR = 0x01, DMA_CTL_READ = 0x02, DMA_CTL_SELECT = 0x08,
                          DMA_CTL_WRITE = 0x10;
static constexpr uint32_t DRM_FORMAT_XRGB8888 = 0x34325258; // fourcc "XR24"

static uintptr_t fw_cfg;

static inline uint16_t be16(uint16_t v) {
    return __builtin_bswap16(v);
}
static inline uint32_t be32(uint32_t v) {
    return __builtin_bswap32(v);
}
static inline uint64_t be64(uint64_t v) {
    return __builtin_bswap64(v);
}

struct FwCfgDmaAccess {
    uint32_t control, length;
    uint64_t address;
};

// Runs one fw_cfg DMA transfer on the item `key`; returns false on error.
static bool fw_cfg_dma(uint16_t key, uint32_t ctl, void* buf, uint32_t len) {
    alignas(16) static volatile FwCfgDmaAccess acc;
    acc.control = be32((static_cast<uint32_t>(key) << 16) | DMA_CTL_SELECT | ctl);
    acc.length = be32(len);
    acc.address = be64(reinterpret_cast<uint64_t>(buf));
    asm volatile("" ::: "memory");
    mmio_write64(fw_cfg + 16, be64(reinterpret_cast<uint64_t>(&acc))); // starts the transfer
    uint32_t c;
    while ((c = be32(acc.control)) & ~DMA_CTL_ERROR) {
    } // cleared when done
    return (c & DMA_CTL_ERROR) == 0;
}

struct FwCfgFile {
    uint32_t size;
    uint16_t select, reserved;
    char name[56];
};

static bool streq(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

alignas(4096) static uint32_t ramfb_pixels[FB_H][FB_W]; // XRGB8888, 3 MiB BSS
static bool ramfb_ok = false;

bool ramfb_init(uintptr_t fw_cfg_base) {
    fw_cfg = fw_cfg_base;
    // The file directory: a big-endian entry count followed by the entries.
    static struct {
        uint32_t count;
        FwCfgFile files[64];
    } dir;
    if (!fw_cfg_dma(FW_CFG_FILE_DIR, DMA_CTL_READ, &dir, sizeof dir))
        return false;
    uint32_t n = be32(dir.count);
    if (n > 64)
        n = 64;

    for (uint32_t i = 0; i < n; ++i) {
        if (!streq(dir.files[i].name, "etc/ramfb"))
            continue;
        struct __attribute__((packed)) {
            uint64_t addr;
            uint32_t fourcc, flags, width, height, stride;
        } static cfg;
        cfg.addr = be64(reinterpret_cast<uint64_t>(&ramfb_pixels[0][0]));
        cfg.fourcc = be32(DRM_FORMAT_XRGB8888);
        cfg.flags = 0;
        cfg.width = be32(FB_W);
        cfg.height = be32(FB_H);
        cfg.stride = be32(FB_W * 4);
        ramfb_ok = fw_cfg_dma(be16(dir.files[i].select), DMA_CTL_WRITE, &cfg, sizeof cfg);
        hal_puts(ramfb_ok ? "[ramfb: 1024x768]\n" : "[ramfb: configuration failed]\n");
        return ramfb_ok;
    }
    hal_puts("[ramfb: none (run QEMU with -device ramfb)]\n");
    return false;
}

// The shadow buffer's layout and change tracking live in framebuffer.cpp.
void ramfb_flush() {
    if (ramfb_ok)
        fb_expand_xrgb(&ramfb_pixels[0][0]);
}
