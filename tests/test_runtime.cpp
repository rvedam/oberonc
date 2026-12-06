// Host unit tests for the bare-metal runtime's shared devices:
// runtime/po_devices.cpp (RAM disk, serial → PS/2 keyboard, mouse word,
// display-flush throttle), runtime/framebuffer.cpp (1bpp shadow buffer →
// XRGB) and tools/mkpodisk.py (the RAM disk's file-system image).
//
// The runtime files are compiled for the host. This file stands in for the
// rest of the kernel: the HAL functions they call (serial input, clock,
// display flush, debug output) and the po_disk_image symbols that
// po_disk_image.S defines in a real kernel.
//
// The devices keep their state in statics, and Catch2 may run several test
// cases in one process, so every test leaves the devices idle: keyboard FIFO
// drained, serial input consumed, clock only moving forward.

#include <catch2/catch_test_macros.hpp>
#include "platform/hal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#ifndef INPUT_MOD_PATH
#error "INPUT_MOD_PATH must be defined by CMake"
#endif

// ---------------------------------------------------------------------------
// The kernel side: fake HAL and RAM-disk symbols
// ---------------------------------------------------------------------------

namespace {
constexpr int64_t SECTOR = 1024;
constexpr int64_t DISK_SECTORS = 64;

std::deque<int> serialInput; // characters "typed" on the serial console
int64_t clockMs = 0;         // HAL_Time
int flushes = 0;             // hal_display_flush calls
std::string debugLog;        // hal_puts / hal_put_hex output
} // namespace

extern "C" {
int hal_getc() {
    if (serialInput.empty())
        return -1;
    int c = serialInput.front();
    serialInput.pop_front();
    return c;
}
void hal_puts(const char* s) {
    debugLog += s;
}
void hal_put_hex(uint64_t v) {
    debugLog += std::to_string(v);
}
int64_t HAL_Time() {
    return clockMs;
}
void hal_display_flush() {
    ++flushes;
}
}

// po_devices.cpp addresses the disk as [po_disk_image, po_disk_image_end).
// Two separate C++ arrays are not guaranteed to be adjacent, so define both
// labels around one block, as po_disk_image.S does.
#define RT_STR2(x) #x
#define RT_STR(x) RT_STR2(x)
#define RT_SYM(name) RT_STR(__USER_LABEL_PREFIX__) #name
__asm__(".data\n"
        ".p2align 4\n"
        ".globl " RT_SYM(po_disk_image) "\n" RT_SYM(
            po_disk_image) ":\n"
                           ".space 65536\n" // DISK_SECTORS * SECTOR
                           ".globl " RT_SYM(po_disk_image_end) "\n" RT_SYM(
                               po_disk_image_end) ":\n"
                                                  ".text\n");
extern "C" uint8_t po_disk_image[];
extern "C" uint8_t po_disk_image_end[];

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace {

std::string readFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + p.string());
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// Input.Mod's KTab: the $…$ byte string in Input.Init.
std::array<uint8_t, 256> inputModKTab() {
    std::string src = readFile(INPUT_MOD_PATH);
    size_t start = src.find("SYSTEM.ADR($");
    REQUIRE(start != std::string::npos);
    start += std::strlen("SYSTEM.ADR($");
    size_t end = src.find('$', start);
    REQUIRE(end != std::string::npos);
    std::string hex;
    for (char c : src.substr(start, end - start))
        if (std::isxdigit(static_cast<unsigned char>(c)))
            hex += c;
    REQUIRE(hex.size() == 512);
    std::array<uint8_t, 256> t{};
    for (size_t i = 0; i < 256; ++i)
        t[i] = static_cast<uint8_t>(std::stoi(hex.substr(2 * i, 2), nullptr, 16));
    return t;
}

// Input.Peek and Input.Read, transcribed: decodes the scan codes the kernel
// hands to Input.Mod back into the characters Oberon would see.
struct InputDecoder {
    std::array<uint8_t, 256> ktab = inputModKTab();
    bool up = false, shift = false, ctrl = false, recd = false;
    uint8_t code = 0;

    // Reads until no scan code is available (bit 28 of the mouse word).
    std::string readAll() {
        std::string out;
        while ((HAL_Mouse() >> 28) & 1) {
            code = static_cast<uint8_t>(HAL_Keyboard());
            if (code == 0xF0) {
                up = true;
                continue;
            }
            if (code == 0xE0)
                continue; // Ext: ignored by Read
            if (code == 0x12 || code == 0x59)
                shift = !up;
            else if (code == 0x14)
                ctrl = !up;
            else if (!up)
                recd = true;
            up = false;
            if (recd) {
                uint8_t c = code;
                if (shift || ctrl)
                    c = static_cast<uint8_t>(c + 0x80);
                char ch = static_cast<char>(ktab[c]);
                if (ctrl)
                    ch = static_cast<char>(ch % 0x20);
                out += ch;
                recd = false;
            }
        }
        return out;
    }
};

void type(const std::string& s) {
    for (char c : s)
        serialInput.push_back(static_cast<unsigned char>(c));
}

uint32_t* shadow() {
    return reinterpret_cast<uint32_t*>(HAL_FramebufferBase());
}
constexpr int WORDS = FB_W / 32;

// One XRGB frame buffer for the whole process: fb_expand_xrgb only redraws
// words that changed since its last call, so every call must get the same one.
std::vector<uint32_t>& screen() {
    static std::vector<uint32_t> px(static_cast<size_t>(FB_W) * FB_H);
    return px;
}
uint32_t& pixel(int x, int line) { // line 0 = top of the screen
    return screen()[static_cast<size_t>(line) * FB_W + static_cast<size_t>(x)];
}

// A scratch directory under the build tree, unique to this process.
struct Scratch {
    std::filesystem::path dir;
    Scratch()
        : dir(std::filesystem::path(RUNTIME_TEST_DIR) /
              ("runtime_tests_" + std::to_string(::getpid()))) {
        std::filesystem::create_directories(dir);
    }
    ~Scratch() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

int32_t le32(const uint8_t* p) {
    return static_cast<int32_t>(uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 |
                                uint32_t(p[3]) << 24);
}

std::array<uint8_t, SECTOR> readSector(int64_t sec) {
    std::array<uint8_t, SECTOR> buf{};
    HAL_ReadSector(sec, reinterpret_cast<int64_t>(buf.data()));
    return buf;
}

} // namespace

// ---------------------------------------------------------------------------
// Keyboard: serial characters → PS/2 scan codes → Input.Mod
// ---------------------------------------------------------------------------

TEST_CASE("Runtime: typed characters reach Oberon through Input.Mod's table",
          "[runtime][keyboard]") {
    InputDecoder in;
    std::string typed, expected;
    for (int c = 0x20; c <= 0x7E; ++c)
        typed += static_cast<char>(c);
    expected = typed;
    typed += "\t\x1b\r\b"; // keys with their own scan codes
    expected += "\t\x1b\r\b";
    typed += "\n\x7f"; // terminal Enter and Backspace
    expected += "\r\b";
    for (int c = 1; c <= 26; ++c) // Ctrl+A .. Ctrl+Z
        if (c != '\n') {
            typed += static_cast<char>(c);
            expected += static_cast<char>(c);
        }

    // Far more scan codes than the 64-byte FIFO holds: the serial side must
    // wait for room instead of dropping or splitting a key press.
    type(typed);
    CHECK(in.readAll() == expected);
    CHECK(serialInput.empty());
    CHECK_FALSE(in.shift); // every modifier press was released
    CHECK_FALSE(in.ctrl);
}

TEST_CASE("Runtime: characters without a key produce no scan codes", "[runtime][keyboard]") {
    InputDecoder in;
    type(std::string("\x80\xc3\xff", 3));
    type(std::string(1, '\0'));
    CHECK(in.readAll().empty());
    CHECK(serialInput.empty());
    type("ok"); // and the keyboard still works after them
    CHECK(in.readAll() == "ok");
}

// ---------------------------------------------------------------------------
// Mouse word and display refresh
// ---------------------------------------------------------------------------

TEST_CASE("Runtime: the mouse word rests mid-screen with no keys", "[runtime][mouse]") {
    int64_t w = HAL_Mouse();
    // Decoded as Input.Mouse does.
    CHECK(w % 0x400 == 512);
    CHECK((w / 0x1000) % 0x400 == 384);
    CHECK((w / 0x1000000) % 8 == 0);
    CHECK(((w >> 28) & 1) == 0); // no keyboard data pending
}

TEST_CASE("Runtime: HAL_Mouse refreshes the display at most every 40 ms", "[runtime][mouse]") {
    clockMs += 1000; // well past any earlier flush
    int before = flushes;
    HAL_Mouse();
    CHECK(flushes == before + 1);
    HAL_Mouse();
    clockMs += 39;
    HAL_Mouse();
    CHECK(flushes == before + 1);
    clockMs += 1;
    HAL_Mouse();
    CHECK(flushes == before + 2);
}

// ---------------------------------------------------------------------------
// RAM disk and its image
// ---------------------------------------------------------------------------

#ifdef MKPODISK_SCRIPT
// Command prefix that runs tools/mkpodisk.py.
std::string mkpodisk() {
    return std::string("\"") + MKPODISK_PYTHON + "\" \"" + MKPODISK_SCRIPT + "\"";
}

TEST_CASE("Runtime: mkpodisk.py images read back as FileDir/Files.Mod expect", "[runtime][disk]") {
    constexpr int64_t HS = 352; // Files.Mod HeaderSize
    Scratch scratch;
    struct File {
        std::string name;
        std::string data;
    };
    std::vector<File> files = {
        {"Small.Txt", std::string(100, 's')},
        {"Exact.Txt", std::string(SECTOR - HS, 'x')}, // fills the header sector exactly
        {"Empty.Txt", ""},
        {"Big.Txt", ""},
    };
    for (int i = 0; i < 5000; ++i)
        files[3].data += static_cast<char>('A' + i % 26);

    std::string cmd = mkpodisk() + " \"" + (scratch.dir / "disk.img").string() + "\" " +
                      std::to_string(DISK_SECTORS);
    for (auto& f : files) {
        std::ofstream(scratch.dir / f.name, std::ios::binary) << f.data;
        cmd += " " + f.name + "=\"" + (scratch.dir / f.name).string() + "\"";
    }
    REQUIRE(std::system(cmd.c_str()) == 0);
    std::string img = readFile(scratch.dir / "disk.img");
    REQUIRE(img.size() == static_cast<size_t>(DISK_SECTORS * SECTOR));
    std::memcpy(po_disk_image, img.data(), img.size());

    // Root directory page at DirRootAdr = 29 (sector 1): names in B-tree order.
    auto dir = readSector(1);
    CHECK(static_cast<uint32_t>(le32(&dir[0])) == 0x9B1EA38Du); // DirMark
    REQUIRE(le32(&dir[4]) == 4);                                // m
    CHECK(le32(&dir[8]) == 0);                                  // p0: no subtree
    const char* order[] = {"Big.Txt", "Empty.Txt", "Exact.Txt", "Small.Txt"};
    for (int i = 0; i < 4; ++i) {
        const uint8_t* e = &dir[64 + i * 40]; // DirEntry: name[32], adr, p
        std::string name(reinterpret_cast<const char*>(e));
        INFO(name);
        CHECK(name == order[i]);
        int32_t adr = le32(e + 32);
        REQUIRE(adr % 29 == 0);
        CHECK(le32(e + 36) == 0);

        // File header, then the data as Files.Mod finds it via sec[].
        auto hdr = readSector(adr / 29);
        CHECK(static_cast<uint32_t>(le32(&hdr[0])) == 0x9BA71D86u); // HeaderMark
        CHECK(std::string(reinterpret_cast<const char*>(&hdr[4])) == name);
        int32_t aleng = le32(&hdr[36]), bleng = le32(&hdr[40]);
        const std::string& want =
            std::find_if(files.begin(), files.end(), [&](auto& f) { return f.name == name; })->data;
        // Files.Mod: aleng * SS + bleng = length + HS; a full last sector is
        // bleng = SS, never bleng = 0 with aleng > 0.
        CHECK(int64_t(aleng) * SECTOR + bleng - HS == static_cast<int64_t>(want.size()));
        CHECK(bleng > 0);
        CHECK(bleng <= SECTOR);
        // Header: mark, name[32], aleng, bleng, date, ext[12], sec[64].
        constexpr size_t SecTab = 4 + 32 + 3 * 4 + 12 * 4;
        CHECK(le32(&hdr[SecTab]) == adr); // sec[0] = the header
        std::string got;
        for (int64_t pos = 0; pos < static_cast<int64_t>(want.size()); ++pos) {
            int64_t a = (pos + HS) / SECTOR, b = (pos + HS) % SECTOR;
            int32_t secAdr = le32(&hdr[SecTab + static_cast<size_t>(a) * 4]);
            REQUIRE(secAdr % 29 == 0);
            got += static_cast<char>(readSector(secAdr / 29)[static_cast<size_t>(b)]);
        }
        CHECK(got == want);
    }
}

TEST_CASE("Runtime: mkpodisk.py rejects what the root page cannot hold", "[runtime][disk]") {
    Scratch scratch;
    auto mk = [&](const std::string& args) {
        std::string cmd = mkpodisk() + " \"" + (scratch.dir / "disk.img").string() + "\" " + args +
                          " 2>/dev/null";
        return std::system(cmd.c_str());
    };
    std::ofstream(scratch.dir / "f", std::ios::binary) << "x";
    std::ofstream(scratch.dir / "big", std::ios::binary) << std::string(70 * SECTOR, 'b');
    std::string f = (scratch.dir / "f").string();

    std::string many = "64";
    for (int i = 0; i < 25; ++i)
        many += " F" + std::to_string(i) + "=\"" + f + "\"";
    CHECK(mk(many) != 0);                                                 // > 24 files
    CHECK(mk("64 " + std::string(32, 'N') + "=\"" + f + "\"") != 0);      // name too long
    CHECK(mk("256 Big=\"" + (scratch.dir / "big").string() + "\"") != 0); // needs extension sectors
    CHECK(mk("3 A=\"" + f + "\" B=\"" + f + "\"") != 0);                  // image too small
    CHECK(mk("64 A=\"" + f + "\"") == 0);
}
#endif

TEST_CASE("Runtime: RAM-disk sectors read back what was written; others are refused",
          "[runtime][disk]") {
    std::array<uint8_t, SECTOR> buf{};
    for (size_t i = 0; i < buf.size(); ++i)
        buf[i] = static_cast<uint8_t>(i * 7);
    HAL_WriteSector(DISK_SECTORS - 1, reinterpret_cast<int64_t>(buf.data()));
    CHECK(readSector(DISK_SECTORS - 1) == buf);
    CHECK(std::memcmp(po_disk_image + (DISK_SECTORS - 1) * SECTOR, buf.data(), SECTOR) == 0);

    debugLog.clear();
    std::array<uint8_t, SECTOR> out;
    out.fill(0xAA);
    HAL_ReadSector(DISK_SECTORS, reinterpret_cast<int64_t>(out.data()));
    CHECK(out == std::array<uint8_t, SECTOR>{}); // zero-filled
    CHECK(debugLog.find("out of range") != std::string::npos);

    std::vector<uint8_t> before(po_disk_image, po_disk_image_end);
    HAL_WriteSector(-1, reinterpret_cast<int64_t>(buf.data()));
    HAL_WriteSector(DISK_SECTORS, reinterpret_cast<int64_t>(buf.data()));
    CHECK(std::vector<uint8_t>(po_disk_image, po_disk_image_end) == before);
}

// ---------------------------------------------------------------------------
// Frame buffer
// ---------------------------------------------------------------------------

TEST_CASE("Runtime: fb_expand_xrgb flips rows and maps bit k to pixel x+k",
          "[runtime][framebuffer]") {
    std::memset(shadow(), 0, sizeof(uint32_t) * FB_H * WORDS);
    shadow()[0 * WORDS + 0] = 1u;                // bottom row, x = 0
    shadow()[0 * WORDS + 1] = 1u << 31;          // bottom row, x = 63
    shadow()[(FB_H - 1) * WORDS + 31] = 1u << 5; // top row, x = 997
    fb_expand_xrgb(screen().data());

    CHECK(pixel(0, FB_H - 1) == 0x00FFFFFFu);
    CHECK(pixel(63, FB_H - 1) == 0x00FFFFFFu);
    CHECK(pixel(32 * 31 + 5, 0) == 0x00FFFFFFu);
    size_t white = 0, other = 0;
    for (uint32_t p : screen()) {
        if (p == 0x00FFFFFFu)
            ++white;
        else if (p != 0u)
            ++other;
    }
    CHECK(white == 3);
    CHECK(other == 0);
}

TEST_CASE("Runtime: fb_expand_xrgb redraws only words that changed", "[runtime][framebuffer]") {
    std::memset(shadow(), 0, sizeof(uint32_t) * FB_H * WORDS);
    fb_expand_xrgb(screen().data());

    // Mark two pixels the expansion would overwrite if it redrew their words.
    pixel(100, 10) = 0x123u; // word unchanged below
    pixel(200, 10) = 0x456u; // word changed below
    shadow()[(FB_H - 1 - 10) * WORDS + 200 / 32] = 1u << (200 % 32);
    fb_expand_xrgb(screen().data());

    CHECK(pixel(100, 10) == 0x123u);      // skipped
    CHECK(pixel(200, 10) == 0x00FFFFFFu); // redrawn
    CHECK(pixel(201, 10) == 0u);

    pixel(100, 10) = 0; // leave the screen consistent
}
