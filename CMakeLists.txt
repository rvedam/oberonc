# 3.20: CMAKE_CXX_STANDARD 23; 3.18: file(CONFIGURE) (bare_arch.stamp).
cmake_minimum_required(VERSION 3.20)
# C is needed by LLVM's CMake package. The kernel's assembly is built with
# BARE_CC custom commands, not CMake's ASM language.
project(oberonc C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# -std=c++23, not -std=gnu++23.
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# CMake knowing a C++23 flag for the compiler (clang 14 gets -std=c++2b) does
# not mean the compiler implements C++23: compile tests/host_cxx23.cpp with the
# settings above and stop here, before anything is generated, if it fails.
try_compile(OBERONC_HOST_CXX23 ${CMAKE_BINARY_DIR}/host_cxx23
    ${CMAKE_SOURCE_DIR}/tests/host_cxx23.cpp
    CXX_STANDARD ${CMAKE_CXX_STANDARD}
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS ${CMAKE_CXX_EXTENSIONS}
    OUTPUT_VARIABLE _host_cxx23_log)
if(NOT OBERONC_HOST_CXX23)
    file(WRITE ${CMAKE_BINARY_DIR}/host_cxx23.log "${_host_cxx23_log}")
    message(FATAL_ERROR
        "CMAKE_CXX_COMPILER = '${CMAKE_CXX_COMPILER}' cannot compile C++23 "
        "(${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}, but GCC 14 or clang 18 "
        "and newer are needed). Choose another with -DCMAKE_CXX_COMPILER=<path> in a "
        "fresh build directory. The compiler's output is in "
        "${CMAKE_BINARY_DIR}/host_cxx23.log")
endif()

# std::views::enumerate (C++23) is in GCC 14's libstdc++ but not in libc++ 19
# or AppleClang 21's, so the code does not use it. Report it on every
# configure, so a new compiler shows when it can be adopted (cpp23-plan.md).
try_compile(OBERONC_HOST_ENUMERATE ${CMAKE_BINARY_DIR}/cxx23_enumerate
    ${CMAKE_SOURCE_DIR}/tests/cxx23_enumerate.cpp
    CXX_STANDARD ${CMAKE_CXX_STANDARD}
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS ${CMAKE_CXX_EXTENSIONS})
if(OBERONC_HOST_ENUMERATE)
    message(STATUS "std::views::enumerate: available in this standard library "
                   "(not used until every host compiler has it; see cpp23-plan.md)")
else()
    message(STATUS "std::views::enumerate: not available in this standard library")
endif()

# Warnings for our own targets only (linked PRIVATE into each), not for
# third-party code such as Catch2.
add_library(oberonc_warnings INTERFACE)
target_compile_options(oberonc_warnings INTERFACE -Wall -Wextra -Wpedantic)
# Warnings are errors by default (CLAUDE.md, Build Quality). Turn this off to
# try a compiler that warns about something we have not fixed yet.
option(OBERONC_WERROR "Treat compiler warnings in our own code as errors" ON)
if(OBERONC_WERROR)
    target_compile_options(oberonc_warnings INTERFACE -Werror)
endif()

# ---- LLVM 18 or newer ------------------------------------------------------
# The code generator relies on opaque pointers and the LLVM 17+ API, and the
# bare-metal runtime is compiled as C++23 by the same LLVM's clang. These are
# the versions searched for, newest first, here and for the kernel tools below.
set(OBERONC_LLVM_MIN 18)
set(OBERONC_LLVM_VERSIONS 22 21 20 19 18)
# Probe known install prefixes (Homebrew on Apple Silicon and Intel, then
# Debian/Ubuntu; then Homebrew's unversioned keg) so the user doesn't have to
# pass -DLLVM_DIR.
if(NOT LLVM_DIR)
    set(_llvm_probes "")
    foreach(ver IN LISTS OBERONC_LLVM_VERSIONS)
        list(APPEND _llvm_probes
            "/opt/homebrew/opt/llvm@${ver}/lib/cmake/llvm"
            "/usr/local/opt/llvm@${ver}/lib/cmake/llvm"
            "/usr/lib/llvm-${ver}/lib/cmake/llvm")
    endforeach()
    list(APPEND _llvm_probes
        "/opt/homebrew/opt/llvm/lib/cmake/llvm"
        "/usr/local/opt/llvm/lib/cmake/llvm")
    foreach(probe IN LISTS _llvm_probes)
        if(EXISTS "${probe}/LLVMConfig.cmake")
            set(LLVM_DIR "${probe}" CACHE PATH "LLVM cmake config dir" FORCE)
            break()
        endif()
    endforeach()
endif()
find_package(LLVM REQUIRED CONFIG)
message(STATUS "LLVM version: ${LLVM_PACKAGE_VERSION}")
if(LLVM_VERSION_MAJOR LESS OBERONC_LLVM_MIN)
    message(FATAL_ERROR
        "oberonc needs LLVM ${OBERONC_LLVM_MIN} or newer, but LLVM_DIR (${LLVM_DIR}) "
        "is LLVM ${LLVM_PACKAGE_VERSION}.\n"
        "Install a newer LLVM (Debian/Ubuntu: apt install llvm-19-dev; macOS: "
        "brew install llvm@19). In an existing build tree, reconfigure with\n"
        "  -ULLVM_DIR -UBARE_CC -UBARE_CXX -UBARE_LD -UBARE_AR\n"
        "or use a fresh build directory.")
endif()
message(STATUS "LLVM include dir: ${LLVM_INCLUDE_DIRS}")
llvm_map_components_to_libnames(LLVM_LIBS
    core support irreader passes nativecodegen mc asmprinter)

# ---- Parser/lexer library (no LLVM dependency) ----------------------------
set(LIB_SOURCES
    src/lexer.cpp
    src/parser.cpp
    src/link.cpp
)
add_library(oberonc_lib STATIC ${LIB_SOURCES})
target_include_directories(oberonc_lib PUBLIC src)
target_link_libraries(oberonc_lib PRIVATE oberonc_warnings)

# ---- Code-generator library (depends on LLVM) -----------------------------
set(CODEGEN_SOURCES
    src/codegen.cpp
    src/codegen_gen.cpp
)
add_library(oberonc_codegen STATIC ${CODEGEN_SOURCES})
target_include_directories(oberonc_codegen PUBLIC src)
# SYSTEM: LLVM's headers are not ours; their warnings are not reported.
target_include_directories(oberonc_codegen SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
# LLVM_DEFINITIONS is one space-separated string ("-D_GNU_SOURCE -D..."):
# split it into a list. PUBLIC, because every file that includes LLVM's
# headers (codegen.hpp, main.cpp, the codegen tests) needs the same defines.
separate_arguments(_llvm_definitions NATIVE_COMMAND "${LLVM_DEFINITIONS}")
target_compile_definitions(oberonc_codegen PUBLIC ${_llvm_definitions})
target_link_libraries(oberonc_codegen PUBLIC oberonc_lib ${LLVM_LIBS}
                                      PRIVATE oberonc_warnings)

# ---- Oberon runtime (C++23, extern "C" symbols) ---------------------------
add_library(oberon_runtime STATIC runtime/oberon_runtime.cpp)
target_link_libraries(oberon_runtime PRIVATE oberonc_warnings)

# ---- Compiler driver -------------------------------------------------------
add_executable(oberonc src/main.cpp)
target_link_libraries(oberonc PRIVATE oberonc_codegen oberon_runtime oberonc_warnings)
# Pass the runtime library path so the compiler can link user programs
target_compile_definitions(oberonc PRIVATE
    OBERON_RUNTIME_LIB="$<TARGET_FILE:oberon_runtime>")

# ---- Optional: AddressSanitizer -------------------------------------------
option(ENABLE_ASAN "Enable AddressSanitizer" OFF)
# PUBLIC on oberonc_lib, so the compiler, the code generator and both test
# executables are all compiled and linked with the sanitizers. The hosted
# runtime (oberon_runtime) stays uninstrumented: Oberon programs, including
# those the execution tests build, link it with a plain `cc`.
if(ENABLE_ASAN)
    target_compile_options(oberonc_lib PUBLIC -fsanitize=address,undefined)
    target_link_options(oberonc_lib    PUBLIC -fsanitize=address,undefined)
endif()

# ---- Optional: source-based code coverage (clang) -------------------------
# Instruments the compiler, the code generator and the test executables
# (PUBLIC on oberonc_lib), and the runtime host tests. As with ENABLE_ASAN,
# the hosted runtime (oberon_runtime) stays uninstrumented: Oberon programs
# link it with a plain `cc`, which would fail on ___llvm_profile_runtime.
# Each test process writes <build>/coverage/<pid>.profraw; merge them with
# llvm-profdata and report with llvm-cov (Xcode's, via xcrun, for Apple clang).
option(ENABLE_COVERAGE "Instrument for source-based code coverage (clang only)" OFF)
if(ENABLE_COVERAGE)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "ENABLE_COVERAGE needs clang (found ${CMAKE_CXX_COMPILER_ID})")
    endif()
    set(OBERONC_COVERAGE_FLAGS -fprofile-instr-generate -fcoverage-mapping)
    target_compile_options(oberonc_lib PUBLIC ${OBERONC_COVERAGE_FLAGS})
    target_link_options(oberonc_lib    PUBLIC ${OBERONC_COVERAGE_FLAGS})
endif()

# ---- Optional: Valgrind memcheck ------------------------------------------
option(ENABLE_VALGRIND "Add valgrind_tests target for memcheck" OFF)
if(ENABLE_VALGRIND)
    find_program(VALGRIND valgrind REQUIRED)
    set(VALGRIND_BASE
        ${VALGRIND}
        --error-exitcode=1
        --track-origins=yes
        --num-callers=20)
    # Parser/lexer suite: no LLVM globals — check all leak kinds
    set(VALGRIND_PARSER  ${VALGRIND_BASE} --leak-check=full)
    # Codegen suite: LLVM has benign "still reachable" singletons —
    # only report definite/indirect leaks to avoid false positives
    set(VALGRIND_CODEGEN ${VALGRIND_BASE} --leak-check=full
        --show-leak-kinds=definite,indirect)

    add_custom_target(valgrind_tests
        COMMAND ${VALGRIND_PARSER}  $<TARGET_FILE:oberonc_tests>
        COMMAND ${VALGRIND_CODEGEN} $<TARGET_FILE:oberonc_codegen_tests>
        DEPENDS oberonc_tests oberonc_codegen_tests
        COMMENT "Running test suites under Valgrind memcheck"
        USES_TERMINAL)
endif()

# ---- Catch2 via FetchContent -----------------------------------------------
include(FetchContent)
FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG        v3.7.1
)
FetchContent_MakeAvailable(Catch2)

# ---- Test executable (parser/lexer only — no LLVM) ------------------------
add_executable(oberonc_tests
    tests/test_lexer.cpp
    tests/test_parser.cpp
)
target_link_libraries(oberonc_tests PRIVATE oberonc_lib Catch2::Catch2WithMain oberonc_warnings)

# ---- Test executable (codegen — requires LLVM) ----------------------------
add_executable(oberonc_codegen_tests
    tests/test_codegen.cpp
    tests/test_run.cpp
)
target_link_libraries(oberonc_codegen_tests PRIVATE oberonc_codegen Catch2::Catch2WithMain
                                                    oberonc_warnings)
add_dependencies(oberonc_codegen_tests oberon_runtime)
# Inject the absolute path to the tests/ directory so test fixtures are findable
# regardless of working directory; the run tests link against the runtime.
target_compile_definitions(oberonc_codegen_tests PRIVATE
    TEST_MODULE_DIR="${CMAKE_SOURCE_DIR}/tests"
    OBERON_RUNTIME_LIB="$<TARGET_FILE:oberon_runtime>")

# ---- Test executable (runtime host tests — no LLVM) -----------------------
# The bare-metal runtime's board-independent parts (input core, serial
# keyboard bridge, RAM disk, frame buffer, hardware description, DMA),
# compiled for the host;
# tests/test_runtime.cpp fakes the rest of the kernel (HAL, board tables).
find_package(Python3 COMPONENTS Interpreter)   # tools/mkpodisk.py
add_executable(oberonc_runtime_tests
    tests/test_runtime.cpp
    runtime/input/input_core.cpp
    runtime/drivers/serial_keyboard.cpp
    runtime/storage/ramdisk.cpp
    runtime/framebuffer.cpp
    runtime/hw/hw_static.cpp
    runtime/hw/identity_map.cpp
    runtime/hw/dma.cpp
)
target_include_directories(oberonc_runtime_tests PRIVATE runtime)
target_link_libraries(oberonc_runtime_tests PRIVATE Catch2::Catch2WithMain oberonc_warnings)
target_compile_definitions(oberonc_runtime_tests PRIVATE
    INPUT_MOD_PATH="${CMAKE_SOURCE_DIR}/project-oberon/Input.Mod"
    RUNTIME_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
# Without Python the mkpodisk.py tests are left out.
if(Python3_Interpreter_FOUND)
    target_compile_definitions(oberonc_runtime_tests PRIVATE
        MKPODISK_PYTHON="${Python3_EXECUTABLE}"
        MKPODISK_SCRIPT="${CMAKE_SOURCE_DIR}/tools/mkpodisk.py")
endif()
if(ENABLE_ASAN)
    target_compile_options(oberonc_runtime_tests PRIVATE -fsanitize=address,undefined)
    target_link_options(oberonc_runtime_tests    PRIVATE -fsanitize=address,undefined)
endif()
if(ENABLE_COVERAGE)
    target_compile_options(oberonc_runtime_tests PRIVATE ${OBERONC_COVERAGE_FLAGS})
    target_link_options(oberonc_runtime_tests    PRIVATE ${OBERONC_COVERAGE_FLAGS})
endif()

include(CTest)
include(Catch)
set(_test_env "")
if(ENABLE_COVERAGE)
    # %p: one file per process, since ctest runs each test case separately.
    set(_test_env PROPERTIES ENVIRONMENT
        "LLVM_PROFILE_FILE=${CMAKE_CURRENT_BINARY_DIR}/coverage/%p.profraw")
endif()
catch_discover_tests(oberonc_tests ${_test_env})
catch_discover_tests(oberonc_codegen_tests ${_test_env})
catch_discover_tests(oberonc_runtime_tests ${_test_env})

# ---- Pre-commit hook (.githooks/pre-commit) ----------------------------------
# The clang-format hook is versioned in .githooks/; each clone enables it once
# with `git config core.hooksPath .githooks`. CMake does not change git config
# itself; it reminds you here while the hook is not enabled.
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" config --get core.hooksPath
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE _hooks_path
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT _hooks_path STREQUAL ".githooks")
        message(WARNING
            "The clang-format pre-commit hook is not enabled in this clone. Run once:\n"
            "  git config core.hooksPath .githooks\n"
            "It needs clang-format 19 (macOS: brew install llvm@19; "
            "Debian/Ubuntu: apt install clang-format-19).")
    endif()
endif()
add_test(NAME pre_commit_hook
         COMMAND bash "${CMAKE_SOURCE_DIR}/tests/hooks/test_pre_commit.sh")
set_tests_properties(pre_commit_hook PROPERTIES LABELS hooks)

# ---- Build-configuration tests (label: build) --------------------------------
# Configuring against an LLVM older than 18 must stop with a clear message.
# Runs only where such an LLVM is installed (Debian/Ubuntu llvm-14..17,
# Homebrew llvm@14..17). It configures this project afresh in a scratch
# directory (cmake --fresh, 3.24+); the LLVM check comes before Catch2 is
# fetched, so it is quick.
set(_old_llvm_dir "")
foreach(v 17 16 15 14)
    foreach(probe
            "/usr/lib/llvm-${v}/lib/cmake/llvm"
            "/opt/homebrew/opt/llvm@${v}/lib/cmake/llvm"
            "/usr/local/opt/llvm@${v}/lib/cmake/llvm")
        if(NOT _old_llvm_dir AND EXISTS "${probe}/LLVMConfig.cmake")
            set(_old_llvm_dir "${probe}")
        endif()
    endforeach()
endforeach()
if(_old_llvm_dir AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    add_test(NAME llvm_version_floor
        COMMAND ${CMAKE_COMMAND} --fresh -S ${CMAKE_SOURCE_DIR}
                -B ${CMAKE_BINARY_DIR}/build_tests/llvm_version_floor
                -DLLVM_DIR=${_old_llvm_dir})
    set_tests_properties(llvm_version_floor PROPERTIES
        LABELS build
        PASS_REGULAR_EXPRESSION "oberonc needs LLVM 18 or newer")

    # The old LLVM's clang++ compiles no C++23 (clang 17 and older lack
    # deducing this), which makes it the compiler the next two tests refuse.
    cmake_path(GET _old_llvm_dir PARENT_PATH _old_llvm_prefix)    # lib/cmake
    cmake_path(GET _old_llvm_prefix PARENT_PATH _old_llvm_prefix) # lib
    cmake_path(GET _old_llvm_prefix PARENT_PATH _old_llvm_prefix) # prefix
    if(EXISTS "${_old_llvm_prefix}/bin/clang++")
        # A host compiler that cannot build C++23 must stop configure before
        # the build system is generated.
        add_test(NAME host_cxx23_floor
            COMMAND ${CMAKE_COMMAND} --fresh -S ${CMAKE_SOURCE_DIR}
                    -B ${CMAKE_BINARY_DIR}/build_tests/host_cxx23_floor
                    -DCMAKE_CXX_COMPILER=${_old_llvm_prefix}/bin/clang++)
        set_tests_properties(host_cxx23_floor PROPERTIES
            LABELS build
            PASS_REGULAR_EXPRESSION "CMAKE_CXX_COMPILER = '[^']*' cannot compile C\\+\\+23")

        # A build tree whose cache still holds an older clang++ as BARE_CXX
        # (from before LLVM 18 was required) must name it and leave the kernel
        # out. Catch2 comes from this tree's copy, so nothing is downloaded.
        add_test(NAME bare_cxx23_floor
            COMMAND ${CMAKE_COMMAND} --fresh -S ${CMAKE_SOURCE_DIR}
                    -B ${CMAKE_BINARY_DIR}/build_tests/bare_cxx23_floor
                    -DBARE_CXX=${_old_llvm_prefix}/bin/clang++
                    -DFETCHCONTENT_SOURCE_DIR_CATCH2=${catch2_SOURCE_DIR})
        set_tests_properties(bare_cxx23_floor PROPERTIES
            LABELS build
            PASS_REGULAR_EXPRESSION "BARE_CXX = '[^']*' cannot compile the kernel's C\\+\\+23")
    endif()
else()
    message(STATUS "No LLVM older than 18 (or CMake older than 3.24): tests "
                   "llvm_version_floor, host_cxx23_floor and bare_cxx23_floor are skipped")
endif()

# Configure must say whether the host's standard library has
# std::views::enumerate, so a new compiler shows when it can be used.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    add_test(NAME host_enumerate_report
        COMMAND ${CMAKE_COMMAND} --fresh -S ${CMAKE_SOURCE_DIR}
                -B ${CMAKE_BINARY_DIR}/build_tests/host_enumerate_report
                -DLLVM_DIR=${LLVM_DIR}
                -DFETCHCONTENT_SOURCE_DIR_CATCH2=${catch2_SOURCE_DIR})
    set_tests_properties(host_enumerate_report PROPERTIES
        LABELS build
        PASS_REGULAR_EXPRESSION "std::views::enumerate: (available|not available)")
endif()

# ---- Generate Hello.ll from Hello.Mod (needed by all kernel targets) --------
add_custom_command(
    OUTPUT ${CMAKE_SOURCE_DIR}/tests/Hello.ll
    COMMAND $<TARGET_FILE:oberonc> --emit-llvm
            ${CMAKE_SOURCE_DIR}/tests/Hello.Mod
            -o ${CMAKE_SOURCE_DIR}/tests/Hello.ll
    DEPENDS oberonc ${CMAKE_SOURCE_DIR}/tests/Hello.Mod
    COMMENT "Generating LLVM IR: Hello.Mod → tests/Hello.ll")

add_custom_target(generate_hello_ll
    DEPENDS ${CMAKE_SOURCE_DIR}/tests/Hello.ll)

# ---- Bare-metal kernels: architecture -----------------------------------------
# One toolchain on every host: clang --target=<arch>-none-elf for the runtime
# and boot stub, llc for Oberon IR, ld.lld for ELF output. The kernels run
# under QEMU:
#   aarch64: qemu-system-aarch64 -M virt (PL011 UART, ramfb display)
#   x86_64:  qemu-system-x86_64 PVH boot (COM1 UART, Bochs VBE display)
# KERNEL_ARCH defaults to the host processor on the first configure.
if(NOT DEFINED CACHE{KERNEL_ARCH})
    string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" _host_cpu)
    if(_host_cpu MATCHES "^(arm64|aarch64)$")
        set(_default_kernel_arch aarch64)
    else()
        set(_default_kernel_arch x86_64)
    endif()
endif()
set(KERNEL_ARCH "${_default_kernel_arch}" CACHE STRING
    "Target architecture for the bare-metal kernels (x86_64, aarch64)")
set_property(CACHE KERNEL_ARCH PROPERTY STRINGS x86_64 aarch64)

if(KERNEL_ARCH MATCHES "^apple-(aarch64|x86_64)$")
    set(BARE_ARCH "${CMAKE_MATCH_1}")
    message(DEPRECATION
        "KERNEL_ARCH=${KERNEL_ARCH} is deprecated; use -DKERNEL_ARCH=${BARE_ARCH} "
        "(the same toolchain is now used on every host)")
elseif(KERNEL_ARCH MATCHES "^(aarch64|x86_64)$")
    set(BARE_ARCH "${KERNEL_ARCH}")
else()
    message(FATAL_ERROR "Unknown KERNEL_ARCH '${KERNEL_ARCH}'. Valid values: x86_64, aarch64")
endif()
message(STATUS "Bare-metal kernel architecture: ${BARE_ARCH}")

# ---- Bare-metal kernels: board -------------------------------------------------
# The board supplies every device, the memory map and the linker script
# (runtime/board/<board>/, described by its board.cmake). Empty means the
# default board for KERNEL_ARCH, so switching KERNEL_ARCH switches the board.
set(KERNEL_BOARD "" CACHE STRING
    "Board for the bare-metal kernels (empty: qemu-virt for aarch64, pc for x86_64)")
set_property(CACHE KERNEL_BOARD PROPERTY STRINGS "" qemu-virt pc)
if(KERNEL_BOARD STREQUAL "")
    if(BARE_ARCH STREQUAL "aarch64")
        set(BARE_BOARD qemu-virt)
    else()
        set(BARE_BOARD pc)
    endif()
else()
    set(BARE_BOARD "${KERNEL_BOARD}")
endif()
set(BARE_BOARD_DIR "${CMAKE_SOURCE_DIR}/runtime/board/${BARE_BOARD}")
if(NOT EXISTS "${BARE_BOARD_DIR}/board.cmake")
    message(FATAL_ERROR "Unknown KERNEL_BOARD '${BARE_BOARD}' (no ${BARE_BOARD_DIR}/board.cmake)")
endif()
include("${BARE_BOARD_DIR}/board.cmake")
if(NOT BOARD_ARCH STREQUAL BARE_ARCH)
    message(FATAL_ERROR "KERNEL_BOARD '${BARE_BOARD}' is a ${BOARD_ARCH} board, but "
        "KERNEL_ARCH is ${BARE_ARCH}")
endif()
message(STATUS "Bare-metal kernel board: ${BARE_BOARD}")

# ---- Bare-metal kernels: tools -------------------------------------------------
# Each tool is a cache variable, so -DBARE_LD=/path/to/ld.lld etc. overrides it.
# An override may also be a program name on PATH (-DBARE_LD=ld.lld-19); it is
# replaced by the full path here.
foreach(var BARE_CC BARE_CXX BARE_LD BARE_AR BARE_LLC)
    if(${var} AND NOT IS_ABSOLUTE "${${var}}")
        find_program(_bare_resolved NAMES "${${var}}")
        if(_bare_resolved)
            message(STATUS "  ${var}: '${${var}}' resolved to ${_bare_resolved}")
            set(${var} "${_bare_resolved}" CACHE FILEPATH "" FORCE)
        endif()
        unset(_bare_resolved CACHE)
    endif()
endforeach()

# llc must read oberonc's IR, so it comes from the LLVM oberonc links against
# (a newer llc is never picked automatically). An llc found by an earlier
# configure is looked up again, so it follows oberonc to a new LLVM; one set
# with -DBARE_LLC= is kept.
if(DEFINED CACHE{_BARE_LLC_AUTO} AND BARE_LLC STREQUAL _BARE_LLC_AUTO)
    unset(BARE_LLC CACHE)
endif()
if(NOT BARE_LLC)
    find_program(BARE_LLC NAMES llc
        HINTS "${LLVM_TOOLS_BINARY_DIR}" NO_DEFAULT_PATH
        DOC "LLVM static compiler (from oberonc's LLVM)")
    find_program(BARE_LLC NAMES llc-${LLVM_VERSION_MAJOR}
        DOC "LLVM static compiler (from oberonc's LLVM)")
    set(_BARE_LLC_AUTO "${BARE_LLC}" CACHE INTERNAL "BARE_LLC as found automatically")
endif()
if(EXISTS "${BARE_LLC}")
    execute_process(COMMAND "${BARE_LLC}" --version
        OUTPUT_VARIABLE _bare_llc_version ERROR_QUIET)
    if(_bare_llc_version MATCHES "LLVM version ([0-9]+)")
        if(NOT CMAKE_MATCH_1 EQUAL LLVM_VERSION_MAJOR)
            message(WARNING
                "BARE_LLC (${BARE_LLC}) is LLVM ${CMAKE_MATCH_1}, but oberonc uses "
                "LLVM ${LLVM_VERSION_MAJOR}, so it may reject oberonc's IR. Reconfigure "
                "with -UBARE_LLC to use oberonc's own llc.")
        endif()
    endif()
endif()

# clang, clang++, ld.lld and llvm-ar should come from the LLVM version oberonc
# links against; a tool from another version is warned about below. Search,
# best first: LLVM18_BIN if set (deprecated), oberonc's LLVM, then the Homebrew
# and Debian/Ubuntu installs (oberonc's version, then the others newest first),
# then -N suffixed names on PATH. Homebrew ships ld.lld in a separate lld@N keg
# (LLVM 19 and newer), so those are searched next to each llvm@N.
set(_bare_llvm_versions ${OBERONC_LLVM_VERSIONS})
list(REMOVE_ITEM _bare_llvm_versions ${LLVM_VERSION_MAJOR})
list(PREPEND _bare_llvm_versions ${LLVM_VERSION_MAJOR})
set(_bare_dirs "")
# Build trees configured for apple-* before 2026-11 have LLVM18_BIN cached at
# its old default, which the list below searches anyway: only a value the user
# chose is honoured (and warned about).
if(LLVM18_BIN AND NOT LLVM18_BIN STREQUAL "/opt/homebrew/opt/llvm@18/bin")
    message(DEPRECATION "LLVM18_BIN is deprecated; the kernel tools are found "
        "automatically, or set BARE_CC/BARE_CXX/BARE_LD/BARE_AR/BARE_LLC")
    list(APPEND _bare_dirs "${LLVM18_BIN}")
endif()
list(APPEND _bare_dirs "${LLVM_TOOLS_BINARY_DIR}")
foreach(v IN LISTS _bare_llvm_versions)
    list(APPEND _bare_dirs
        "/opt/homebrew/opt/llvm@${v}/bin" "/opt/homebrew/opt/lld@${v}/bin"
        "/usr/local/opt/llvm@${v}/bin" "/usr/local/opt/lld@${v}/bin"
        "/usr/lib/llvm-${v}/bin")
endforeach()
list(APPEND _bare_dirs
    "/opt/homebrew/opt/llvm/bin" "/opt/homebrew/opt/lld/bin"
    "/usr/local/opt/llvm/bin" "/usr/local/opt/lld/bin")

foreach(spec
        "BARE_CC:clang:Bare-metal C compiler / assembler"
        "BARE_CXX:clang++:Bare-metal C++ compiler"
        "BARE_LD:ld.lld:ELF linker"
        "BARE_AR:llvm-ar:Archive tool")
    string(REPLACE ":" ";" spec "${spec}")
    list(GET spec 0 var)
    list(GET spec 1 tool)
    list(GET spec 2 doc)
    find_program(${var} NAMES ${tool} HINTS ${_bare_dirs} NO_DEFAULT_PATH DOC "${doc}")
    set(_suffixed "")
    foreach(v IN LISTS _bare_llvm_versions)
        list(APPEND _suffixed ${tool}-${v})
    endforeach()
    find_program(${var} NAMES ${_suffixed} ${tool} NAMES_PER_DIR DOC "${doc}")
endforeach()

if(BARE_ARCH STREQUAL "aarch64")
    set(BARE_TRIPLE    "aarch64-none-elf")
    set(BARE_LLC_MARCH "aarch64")
    set(BARE_ARCH_FLAGS "")
    set(QEMU_NAME      "qemu-system-aarch64")
else()
    set(BARE_TRIPLE    "x86_64-none-elf")
    set(BARE_LLC_MARCH "x86-64")
    # No red zone: exception handlers run on the interrupted stack.
    set(BARE_ARCH_FLAGS -mno-red-zone)
    set(QEMU_NAME      "qemu-system-x86_64")
endif()
set(QEMU_MACHINE ${BOARD_QEMU_ARGS})
set(BARE_ARCH_DIR "${CMAKE_SOURCE_DIR}/runtime/arch/${BARE_ARCH}")
# -nostdinc++ keeps the host's C++ library headers (macOS SDK libc++, which
# needs OS thread APIs; or Linux libstdc++) out of the bare-metal build.
# -DOBERON_BARE_C_HEADERS makes compat_stdint.hpp use clang's own freestanding
# <stdint.h>/<stddef.h> instead.
set(BARE_CXXFLAGS
    --target=${BARE_TRIPLE}
    -std=c++23 -ffreestanding -nostdinc++ -O2 ${BARE_ARCH_FLAGS}
    -Wall -Wextra -Wpedantic
    -DOBERON_BARE_C_HEADERS
    -I${CMAKE_SOURCE_DIR}/runtime
    -I${BARE_ARCH_DIR})
# The same warnings-as-errors switch as the host code (OBERONC_WERROR).
if(OBERONC_WERROR)
    list(APPEND BARE_CXXFLAGS -Werror)
endif()

set(_bare_missing "")
foreach(var BARE_CC BARE_CXX BARE_LD BARE_AR BARE_LLC)
    if(NOT EXISTS "${${var}}")
        list(APPEND _bare_missing "${var} = '${${var}}' (set -D${var}=<path>)")
    else()
        message(STATUS "  ${var}: ${${var}}")
    endif()
endforeach()
# The bare-metal runtime is C++23 (-std=c++23). Compile tests/bare_cxx23.cpp
# with BARE_CXX and BARE_CXXFLAGS; a clang++ that fails it (clang 17 and older,
# usually left in the cache of a build tree configured before LLVM 18 was
# required) leaves the kernel out.
if(EXISTS "${BARE_CXX}")
    execute_process(
        COMMAND "${BARE_CXX}" ${BARE_CXXFLAGS} -fsyntax-only
                "${CMAKE_SOURCE_DIR}/tests/bare_cxx23.cpp"
        RESULT_VARIABLE _bare_cxx23_result
        OUTPUT_QUIET ERROR_QUIET)
    if(NOT _bare_cxx23_result EQUAL 0)
        execute_process(COMMAND "${BARE_CXX}" --version
            OUTPUT_VARIABLE _bare_cxx_version ERROR_QUIET)
        string(REGEX MATCH "^[^\n]*" _bare_cxx_version "${_bare_cxx_version}")
        string(CONCAT _bare_old_cxx
            "BARE_CXX = '${BARE_CXX}' cannot compile the kernel's C++23 "
            "(${_bare_cxx_version}, but clang ${OBERONC_LLVM_MIN} or newer is needed). "
            "Reconfigure with -UBARE_CXX, or set -DBARE_CXX=<path>")
        list(APPEND _bare_missing "${_bare_old_cxx}")
    endif()
endif()
# Every kernel tool should be the LLVM version oberonc links against. Tools
# from another version usually work together, but only by chance, so each one
# is named in a warning; the kernel targets stay. BARE_LLC is warned about
# above, with its own reason, and here only counts towards the summary.
set(_bare_tools_match TRUE)
foreach(var BARE_CC BARE_CXX BARE_LD BARE_AR BARE_LLC)
    if(NOT EXISTS "${${var}}")
        set(_bare_tools_match FALSE) # reported as missing above
        continue()
    endif()
    execute_process(COMMAND "${${var}}" --version
        OUTPUT_VARIABLE _bare_tool_version ERROR_QUIET)
    # clang: "clang version 19.1.7"; ld.lld: "LLD 19.1.7"; llvm-ar and llc:
    # "LLVM version 19.1.7" (each may have a vendor prefix, such as Homebrew).
    if(_bare_tool_version MATCHES "(clang version|LLD|LLVM version) ([0-9]+)\\.")
        set(_bare_tool_major "${CMAKE_MATCH_2}")
    else()
        set(_bare_tool_major "")
    endif()
    if(NOT _bare_tool_major STREQUAL LLVM_VERSION_MAJOR)
        set(_bare_tools_match FALSE)
        if(NOT var STREQUAL "BARE_LLC")
            if(_bare_tool_major STREQUAL "")
                set(_bare_tool_major "an unknown version")
            endif()
            message(WARNING
                "${var} (${${var}}) is LLVM ${_bare_tool_major}, but oberonc uses "
                "LLVM ${LLVM_VERSION_MAJOR}. Install LLVM ${LLVM_VERSION_MAJOR}'s tool "
                "(Homebrew: llvm@${LLVM_VERSION_MAJOR} and lld@${LLVM_VERSION_MAJOR}; "
                "Debian/Ubuntu: clang-${LLVM_VERSION_MAJOR}, lld-${LLVM_VERSION_MAJOR} "
                "and llvm-${LLVM_VERSION_MAJOR}) and reconfigure with -U${var}, or set "
                "-D${var}=<path>.")
        endif()
    endif()
endforeach()
if(_bare_tools_match)
    message(STATUS "Bare-metal kernel tools: LLVM ${LLVM_VERSION_MAJOR}, the same as oberonc")
endif()

if(NOT Python3_Interpreter_FOUND)
    list(APPEND _bare_missing "Python 3 (for tools/mkpodisk.py)")
endif()

# The kernel tools must be the LLVM version oberonc links against: a fresh
# configure has to find all of them (on Homebrew, ld.lld is in the separate
# lld@N keg) and say so. Registered only where that LLVM has a clang, so a
# kernel toolchain of the same version can exist.
if(EXISTS "${LLVM_TOOLS_BINARY_DIR}/clang" AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    add_test(NAME bare_tools_match_llvm
        COMMAND ${CMAKE_COMMAND} --fresh -S ${CMAKE_SOURCE_DIR}
                -B ${CMAKE_BINARY_DIR}/build_tests/bare_tools_match_llvm
                -DLLVM_DIR=${LLVM_DIR} -DKERNEL_ARCH=${KERNEL_ARCH}
                -DFETCHCONTENT_SOURCE_DIR_CATCH2=${catch2_SOURCE_DIR})
    set_tests_properties(bare_tools_match_llvm PROPERTIES
        LABELS build
        PASS_REGULAR_EXPRESSION
            "Bare-metal kernel tools: LLVM ${LLVM_VERSION_MAJOR}, the same as oberonc")
endif()
# A kernel tool from another LLVM version must be named in a warning. The
# stand-in ld.lld only reports version 17, so this runs on any host.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    # CMake wraps warning text, at a place that depends on the path's length.
    string(REPLACE " " "[ \n]+" _bare_mismatch_regex
        "BARE_LD \\([^)]*ld.lld-17.sh\\) is LLVM 17, but oberonc uses LLVM ${LLVM_VERSION_MAJOR}")
    add_test(NAME bare_tools_version_mismatch
        COMMAND ${CMAKE_COMMAND} --fresh -S ${CMAKE_SOURCE_DIR}
                -B ${CMAKE_BINARY_DIR}/build_tests/bare_tools_version_mismatch
                -DLLVM_DIR=${LLVM_DIR} -DKERNEL_ARCH=${KERNEL_ARCH}
                -DBARE_LD=${CMAKE_SOURCE_DIR}/tests/configure/ld.lld-17.sh
                -DFETCHCONTENT_SOURCE_DIR_CATCH2=${catch2_SOURCE_DIR})
    set_tests_properties(bare_tools_version_mismatch PROPERTIES
        LABELS build
        PASS_REGULAR_EXPRESSION "${_bare_mismatch_regex}")
endif()

# build_kernel.sh reads these to report why the kernel targets are missing.
list(JOIN _bare_missing "; " _bare_missing_line)
set(BARE_MISSING "${_bare_missing_line}" CACHE INTERNAL "Missing kernel tools")
if(_bare_missing)
    set(BARE_KERNEL_TARGETS OFF CACHE INTERNAL "Kernel targets are configured")
    list(JOIN _bare_missing "\n  " _bare_missing_str)
    message(WARNING
        "Bare-metal kernel targets and boot smoke tests are disabled; missing:\n"
        "  ${_bare_missing_str}\n"
        "The compiler and unit tests are not affected.")
else()
    set(BARE_KERNEL_TARGETS ON CACHE INTERNAL "Kernel targets are configured")
    set(BARE_LINKER_SCRIPT "${BARE_BOARD_DIR}/kernel.ld")
    # build_kernel.sh links with the same script.
    set(BARE_LINKER_SCRIPT "${BARE_LINKER_SCRIPT}" CACHE INTERNAL "Board linker script")
    # Rewritten only when the target triple or the board changes, so
    # switching KERNEL_ARCH or KERNEL_BOARD in an existing build tree
    # rebuilds every object instead of reusing the other one's.
    set(BARE_ARCH_STAMP "${CMAKE_BINARY_DIR}/bare_arch.stamp")
    file(CONFIGURE OUTPUT "${BARE_ARCH_STAMP}" CONTENT "${BARE_TRIPLE} ${BARE_BOARD}\n")
    file(GLOB_RECURSE BARE_HEADERS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/runtime/*.hpp")
    list(APPEND BARE_HEADERS ${BARE_ARCH_STAMP})

    # Runtime library: the shared sources, the architecture's CPU layer and
    # the board's sources. Each runtime/<path>.cpp|.S → bare/<path>.o.
    set(BARE_RUNTIME_SOURCES
        runtime/oberon_runtime_bare.cpp
        runtime/hal_init.cpp
        runtime/framebuffer.cpp
        runtime/input/input_core.cpp
        runtime/drivers/serial_keyboard.cpp
        runtime/storage/ramdisk.cpp
        runtime/hw/hw_static.cpp
        runtime/hw/identity_map.cpp
        runtime/hw/dma.cpp
        runtime/arch/${BARE_ARCH}/cpu.cpp
        ${BOARD_SOURCES})
    set(BARE_RUNTIME_OBJS "")
    foreach(src IN LISTS BARE_RUNTIME_SOURCES)
        string(REGEX REPLACE "^runtime/" "" rel "${src}")
        string(REGEX REPLACE "\\.(cpp|S)$" ".o" rel "${rel}")
        set(obj "${CMAKE_BINARY_DIR}/bare/${rel}")
        get_filename_component(obj_dir "${obj}" DIRECTORY)
        file(MAKE_DIRECTORY "${obj_dir}")
        if(src MATCHES "\\.S$")
            set(compile ${BARE_CC} --target=${BARE_TRIPLE} -ffreestanding)
        else()
            set(compile ${BARE_CXX} ${BARE_CXXFLAGS})
        endif()
        add_custom_command(
            OUTPUT "${obj}"
            COMMAND ${compile} -c "${CMAKE_SOURCE_DIR}/${src}" -o "${obj}"
            DEPENDS "${CMAKE_SOURCE_DIR}/${src}" ${BARE_HEADERS}
            COMMENT "Compiling ${src} (${BARE_TRIPLE})"
            VERBATIM)
        list(APPEND BARE_RUNTIME_OBJS "${obj}")
    endforeach()

    # Project Oberon file-system image for the RAM disk (storage/ramdisk.cpp).
    # Archive members are only linked when referenced, so the Hello-World
    # kernel does not pull in the disk image.
    set(PO_DISK_IMAGE "${CMAKE_BINARY_DIR}/po_disk.img")
    add_custom_command(
        OUTPUT ${PO_DISK_IMAGE}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/mkpodisk.py
                ${PO_DISK_IMAGE} 1024
                Oberon10.Scn.Fnt=${CMAKE_SOURCE_DIR}/project-oberon/Oberon10.Scn.Fnt
                System.Tool=${CMAKE_SOURCE_DIR}/project-oberon/System.Tool.txt
        DEPENDS ${CMAKE_SOURCE_DIR}/tools/mkpodisk.py
                ${CMAKE_SOURCE_DIR}/project-oberon/Oberon10.Scn.Fnt
                ${CMAKE_SOURCE_DIR}/project-oberon/System.Tool.txt
        COMMENT "Building Project Oberon RAM-disk image")

    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/po_disk_image.o
        COMMAND ${BARE_CC} --target=${BARE_TRIPLE}
                "-DPO_DISK_IMAGE=\"${PO_DISK_IMAGE}\""
                -c ${CMAKE_SOURCE_DIR}/runtime/po_disk_image.S
                -o ${CMAKE_BINARY_DIR}/po_disk_image.o
        DEPENDS ${CMAKE_SOURCE_DIR}/runtime/po_disk_image.S ${PO_DISK_IMAGE} ${BARE_ARCH_STAMP}
        COMMENT "Embedding Project Oberon RAM-disk image"
        VERBATIM)
    list(APPEND BARE_RUNTIME_OBJS ${CMAKE_BINARY_DIR}/po_disk_image.o)

    set(BARE_RUNTIME_LIB ${CMAKE_BINARY_DIR}/liboberon_runtime_bare.a)
    add_custom_command(
        OUTPUT ${BARE_RUNTIME_LIB}
        COMMAND ${CMAKE_COMMAND} -E rm -f ${BARE_RUNTIME_LIB}
        COMMAND ${BARE_AR} rcs ${BARE_RUNTIME_LIB} ${BARE_RUNTIME_OBJS}
        DEPENDS ${BARE_RUNTIME_OBJS}
        COMMENT "Archiving ${BARE_ARCH} runtime library")

    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/boot.o
        COMMAND ${BARE_CC} --target=${BARE_TRIPLE} -ffreestanding
                -c ${BARE_ARCH_DIR}/boot.S
                -o ${CMAKE_BINARY_DIR}/boot.o
        DEPENDS ${BARE_ARCH_DIR}/boot.S ${BARE_ARCH_STAMP}
        COMMENT "Assembling ${BARE_ARCH} boot stub")

    # Boot stub + runtime archive only (used by build_kernel.sh).
    add_custom_target(kernel_runtime
        DEPENDS ${CMAKE_BINARY_DIR}/boot.o ${BARE_RUNTIME_LIB})

    set(BARE_LLC_FLAGS --march=${BARE_LLC_MARCH} -mtriple=${BARE_TRIPLE} --filetype=obj)
    set(BARE_LINK ${BARE_LD} -T ${BARE_LINKER_SCRIPT} ${CMAKE_BINARY_DIR}/boot.o)

    add_custom_target(kernel
        COMMAND ${BARE_LLC} ${BARE_LLC_FLAGS}
                ${CMAKE_SOURCE_DIR}/tests/Hello.ll
                -o ${CMAKE_BINARY_DIR}/hello.o
        COMMAND ${BARE_LINK}
                ${CMAKE_BINARY_DIR}/hello.o
                ${BARE_RUNTIME_LIB}
                -o ${CMAKE_BINARY_DIR}/kernel_${BARE_ARCH}.elf
        DEPENDS generate_hello_ll
                ${CMAKE_BINARY_DIR}/boot.o
                ${BARE_RUNTIME_LIB}
        COMMENT "Linking ${BARE_ARCH} bare-metal kernel → kernel_${BARE_ARCH}.elf")

    # Cached per architecture, so switching KERNEL_ARCH picks the right QEMU.
    find_program(QEMU_BIN_${BARE_ARCH} ${QEMU_NAME})
    set(QEMU_BIN "${QEMU_BIN_${BARE_ARCH}}")
    set(KERNEL_QEMU_DISPLAY "none" CACHE STRING
        "QEMU -display backend for the run_* targets (none, cocoa, ...)")
    if(QEMU_BIN)
        add_custom_target(run_kernel
            COMMAND ${QEMU_BIN} ${QEMU_MACHINE}
                    -kernel ${CMAKE_BINARY_DIR}/kernel_${BARE_ARCH}.elf
                    -serial stdio -display none -no-reboot
            DEPENDS kernel
            COMMENT "Running ${BARE_ARCH} kernel under QEMU"
            USES_TERMINAL)
        message(STATUS "QEMU found: run_kernel target available")
    endif()

    # ---- Project Oberon: all 14 modules → bootable kernel ------------------
    #
    # Compilation model:
    #   - Dependency modules (all except System) use --init-only, emitting
    #     ModuleName_init() as their public entry point.
    #   - System.Mod is the top-level: it emits oberon_main(), which calls
    #     every imported module's _init() in dependency order, then runs
    #     System's own BEGIN…END body.
    #   - All modules are compiled with --int32 (Project Oberon's 32-bit
    #     INTEGER/SET/REAL), which their record layouts and disk format need.
    # Boot sequence: _start → hal_init → oberon_main → (System body enters
    # Oberon.Loop, which never returns).
    #
    # External symbols: Oberon_NEW, Oberon_Trap and the HAL_* functions
    # (framebuffer, heap bounds, timer, mouse/keyboard, RAM-disk sectors), all
    # provided by liboberon_runtime_bare.a.

    set(PO_DIR   "${CMAKE_SOURCE_DIR}/project-oberon")
    set(PO_BUILD "${CMAKE_BINARY_DIR}/project-oberon")
    file(MAKE_DIRECTORY "${PO_BUILD}")
    # Every module's IR depends on the interfaces of the modules it imports.
    file(GLOB PO_SOURCES "${PO_DIR}/*.Mod")

    set(PO_DEPS
        Kernel Display Input FileDir Files Modules Fonts Viewers
        Texts Oberon MenuViewers TextFrames Edit)

    set(PO_OBJ_FILES "")
    foreach(mod IN LISTS PO_DEPS ITEMS System)
        set(ll_out  "${PO_BUILD}/${mod}.ll")
        set(obj_out "${PO_BUILD}/${mod}.o")
        if(mod STREQUAL "System")
            set(mode_flags "")            # top level: emits oberon_main()
        else()
            set(mode_flags --init-only)
        endif()
        add_custom_command(
            OUTPUT  "${ll_out}"
            COMMAND $<TARGET_FILE:oberonc> --emit-llvm ${mode_flags} --int32
                    --module-path "${PO_DIR}"
                    -o "${ll_out}"
                    "${PO_DIR}/${mod}.Mod"
            DEPENDS oberonc ${PO_SOURCES}
            COMMENT "PO: ${mod}.Mod → ${mod}.ll"
            VERBATIM)
        add_custom_command(
            OUTPUT  "${obj_out}"
            COMMAND "${BARE_LLC}" ${BARE_LLC_FLAGS} "${ll_out}" -o "${obj_out}"
            DEPENDS "${ll_out}" "${BARE_ARCH_STAMP}"
            COMMENT "PO: ${mod}.ll → ${mod}.o"
            VERBATIM)
        list(APPEND PO_OBJ_FILES "${obj_out}")
    endforeach()

    set(PO_KERNEL "${CMAKE_BINARY_DIR}/project_oberon_${BARE_ARCH}.elf")
    add_custom_target(project_oberon_kernel
        COMMAND ${BARE_LINK} ${PO_OBJ_FILES} "${BARE_RUNTIME_LIB}" -o "${PO_KERNEL}"
        DEPENDS "${CMAKE_BINARY_DIR}/boot.o" "${BARE_RUNTIME_LIB}" ${PO_OBJ_FILES}
        COMMENT "PO: linking Project Oberon kernel → project_oberon_${BARE_ARCH}.elf"
        VERBATIM)

    if(QEMU_BIN)
        add_custom_target(run_project_oberon
            COMMAND "${QEMU_BIN}" ${QEMU_MACHINE}
                    -kernel "${PO_KERNEL}"
                    -serial stdio -display ${KERNEL_QEMU_DISPLAY} -no-reboot
            DEPENDS project_oberon_kernel
            COMMENT "Running Project Oberon kernel under QEMU"
            USES_TERMINAL)
        message(STATUS "run_project_oberon target available")

        # ---- Boot smoke tests (ctest -L smoke) -----------------------------
        # tests/smoke/boot_smoke.py boots each kernel headless: the Hello
        # kernel must print "Hello, World!" on serial, and the Project Oberon
        # desktop must match tests/smoke/po_desktop.png pixel for pixel (both
        # architectures render the same image). A CPU exception or QEMU
        # exiting (triple fault, e.g. a stack overflow) fails the test.
        # Failure artefacts (serial log, last screen) go to smoke/.
        # smoke_build_kernels runs a nested build (it can relink oberonc), so
        # it runs alone (RUN_SERIAL), never alongside the unit tests. For the
        # unit tests only: ctest -LE smoke.
        list(JOIN QEMU_MACHINE " " QEMU_MACHINE_STR)
        set(SMOKE_REF "${CMAKE_SOURCE_DIR}/tests/smoke/po_desktop.png")
        set(SMOKE ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/smoke/boot_smoke.py
            --qemu ${QEMU_BIN} "--machine=${QEMU_MACHINE_STR}"
            --artifacts ${CMAKE_BINARY_DIR}/smoke)

        add_test(NAME smoke_build_kernels
            COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                    --target kernel project_oberon_kernel)
        add_test(NAME smoke_hello_${BARE_ARCH}
            COMMAND ${SMOKE} --kernel ${CMAKE_BINARY_DIR}/kernel_${BARE_ARCH}.elf
                    --expect-serial "Hello, World!" --timeout 30)
        add_test(NAME smoke_project_oberon_${BARE_ARCH}
            COMMAND ${SMOKE} --kernel ${PO_KERNEL} --screen-ref ${SMOKE_REF} --timeout 60)
        set_tests_properties(smoke_build_kernels PROPERTIES
            FIXTURES_SETUP smoke_kernels LABELS smoke RUN_SERIAL TRUE)
        set_tests_properties(smoke_hello_${BARE_ARCH} smoke_project_oberon_${BARE_ARCH}
            PROPERTIES FIXTURES_REQUIRED smoke_kernels LABELS smoke)

        # Regenerate the reference after an intended change to the desktop
        # (review the new PNG before committing it).
        add_custom_target(update_smoke_reference
            COMMAND ${SMOKE} --kernel ${PO_KERNEL} --screen-ref ${SMOKE_REF} --update
            DEPENDS project_oberon_kernel
            COMMENT "Updating tests/smoke/po_desktop.png from the ${BARE_ARCH} desktop"
            VERBATIM)
    else()
        message(WARNING "${QEMU_NAME} not found: the run_* targets and boot smoke "
            "tests are disabled (set -DQEMU_BIN_${BARE_ARCH}=<path>)")
    endif()
endif()

