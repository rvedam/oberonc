# Board: PC (x86_64). Read by CMakeLists.txt; paths are relative to the
# repository root.
set(BOARD_ARCH x86_64)
set(BOARD_SOURCES
    runtime/board/pc/board.cpp
    runtime/drivers/uart/ns16550.cpp
    runtime/drivers/display/vga_text.cpp
    runtime/drivers/display/bochs_vbe.cpp)
# QEMU machine for the run_* targets and the boot smoke tests.
set(BOARD_QEMU_ARGS -vga std)
