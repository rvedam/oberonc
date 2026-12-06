/*
 * QEMU virt memory map, as the level-1 translation table that
 * runtime/arch/aarch64/boot.S installs (TCR: 4 GiB of VA, 4 KiB granule,
 * lookup from level 1).
 *
 * Four 1 GiB identity-mapped blocks:
 *   0x00000000  Device-nGnRnE, never executable (flash, UART, fw_cfg,
 *               virtio-mmio, PCIe MMIO)
 *   0x40000000+ Normal write-back, inner shareable (RAM)
 * Block descriptor: bit 0 valid, bit 1 = 0 block, AttrIndx in [4:2],
 * SH in [9:8], AF bit 10, PXN bit 53, UXN bit 54.
 */
.section .data
.balign 4096
.globl _page_table
_page_table:
    .quad 0x00000000 | (1 << 54) | (1 << 53) | (1 << 10) | (0 << 2) | 1
    .quad 0x40000000 | (1 << 10) | (3 << 8) | (1 << 2) | 1
    .quad 0x80000000 | (1 << 10) | (3 << 8) | (1 << 2) | 1
    .quad 0xC0000000 | (1 << 10) | (3 << 8) | (1 << 2) | 1

/* This code does not require an executable stack */
.section .note.GNU-stack,"",@progbits
