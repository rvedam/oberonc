// QEMU ramfb display through fw_cfg DMA. See ramfb.hpp.
//
// fw_cfg's MMIO registers: selector at +8, DMA address at +16. Its registers
// and all DMA structures are big-endian. QEMU reads and writes guest memory
// for the transfers and the pixels, so every address it is given is a bus
// address on fw_cfg's DMA bus.

#include "drivers/display/ramfb.hpp"

#include "arch_io.hpp"
#include "hal.hpp"

static constexpr uint16_t FW_CFG_FILE_DIR = 0x19;
static constexpr uint32_t DMA_CTL_ERROR = 0x01, DMA_CTL_READ = 0x02, DMA_CTL_SELECT = 0x08,
                          DMA_CTL_WRITE = 0x10;
static constexpr uint32_t DRM_FORMAT_XRGB8888 = 0x34325258; // fourcc "XR24"

static uintptr_t fw_cfg;      // CPU address of the registers
static const DmaBus* dma_bus; // the bus fw_cfg's DMA uses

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
    uint64_t buf_bus, acc_bus;
    if (!dma_bus_address(*dma_bus, buf, len, &buf_bus) ||
        !dma_bus_address(*dma_bus, const_cast<FwCfgDmaAccess*>(&acc), sizeof acc, &acc_bus))
        return false;
    acc.control = be32((static_cast<uint32_t>(key) << 16) | DMA_CTL_SELECT | ctl);
    acc.length = be32(len);
    acc.address = be64(buf_bus);
    dma_sync_for_device(*dma_bus, buf, len);
    dma_sync_for_device(*dma_bus, const_cast<FwCfgDmaAccess*>(&acc), sizeof acc);
    io_barrier();
    mmio_write64(fw_cfg + 16, be64(acc_bus)); // starts the transfer
    uint32_t c;
    do {
        dma_sync_for_cpu(*dma_bus, const_cast<FwCfgDmaAccess*>(&acc), sizeof acc);
        c = be32(acc.control);
    } while (c & ~DMA_CTL_ERROR); // cleared when done
    dma_sync_for_cpu(*dma_bus, buf, len);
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

bool ramfb_init(const HwDevice& dev) {
    fw_cfg = hw_map(dev);
    dma_bus = dev.dma;
    if (fw_cfg == 0 || dma_bus == nullptr) {
        hal_puts("[ramfb: fw_cfg not usable]\n");
        return false;
    }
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
        uint64_t pixels_bus;
        if (!dma_bus_address(*dma_bus, ramfb_pixels, sizeof ramfb_pixels, &pixels_bus)) {
            hal_puts("[ramfb: frame buffer out of DMA reach]\n");
            return false;
        }
        cfg.addr = be64(pixels_bus);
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
// QEMU scans the pixels out of memory, so they are made visible to it.
void ramfb_flush() {
    if (ramfb_ok) {
        fb_expand_xrgb(&ramfb_pixels[0][0]);
        dma_sync_for_device(*dma_bus, ramfb_pixels, sizeof ramfb_pixels);
    }
}
