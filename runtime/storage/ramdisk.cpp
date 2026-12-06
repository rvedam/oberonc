// RAM disk for Project Oberon's file system, shared by all bare-metal boards.
//
// Kernel.Mod was written for the RISC5 board's SD card; it now calls
// HAL_ReadSector / HAL_WriteSector, which read and write 1 KiB sectors of a
// Project Oberon file-system image (built by tools/mkpodisk.py, linked into
// .data by po_disk_image.S). Changes last until the next boot.

#include "compat_stdint.hpp"
#include "platform/hal.hpp"

// ---------------------------------------------------------------------------
// RAM disk
// ---------------------------------------------------------------------------

// Writable copy of the disk image, placed in .data by po_disk_image.S.
extern "C" uint8_t po_disk_image[];
extern "C" uint8_t po_disk_image_end[];

static constexpr int64_t SECTOR_SIZE = 1024;

static void copy_bytes(uint8_t* dst, const uint8_t* src, int64_t n) {
    for (int64_t i = 0; i < n; ++i)
        dst[i] = src[i];
}

static bool sector_in_range(int64_t sec) {
    int64_t nsec = (po_disk_image_end - po_disk_image) / SECTOR_SIZE;
    if (sec >= 0 && sec < nsec)
        return true;
    hal_puts("RAM disk: sector out of range ");
    hal_put_hex(static_cast<uint64_t>(sec));
    hal_puts("\n");
    return false;
}

extern "C" void HAL_ReadSector(int64_t sec, int64_t adr) {
    auto* dst = reinterpret_cast<uint8_t*>(adr);
    if (!sector_in_range(sec)) {
        for (int64_t i = 0; i < SECTOR_SIZE; ++i)
            dst[i] = 0;
        return;
    }
    copy_bytes(dst, po_disk_image + sec * SECTOR_SIZE, SECTOR_SIZE);
}

extern "C" void HAL_WriteSector(int64_t sec, int64_t adr) {
    if (!sector_in_range(sec))
        return;
    copy_bytes(po_disk_image + sec * SECTOR_SIZE, reinterpret_cast<const uint8_t*>(adr),
               SECTOR_SIZE);
}
