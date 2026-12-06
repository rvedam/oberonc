# Board: QEMU virt (aarch64). Read by CMakeLists.txt; paths are relative to
# the repository root.
set(BOARD_ARCH aarch64)
set(BOARD_SOURCES
    runtime/board/qemu-virt/board.cpp
    runtime/board/qemu-virt/memory_map.S
    runtime/drivers/uart/pl011.cpp
    runtime/drivers/display/ramfb.cpp)
# QEMU machine for the run_* targets and the boot smoke tests.
set(BOARD_QEMU_ARGS -M virt -cpu cortex-a57 -device ramfb)
