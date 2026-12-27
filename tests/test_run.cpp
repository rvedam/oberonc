// Execution tests: compile an Oberon program, link it against the hosted
// runtime (liboberon_runtime.a), run it as an ordinary host process, and
// compare its standard output. They check what the generated code does at
// run time, not just that it compiles.
//
// Each program can be compiled in either of oberonc's two type-size modes
// (run()'s `int32` argument):
//
//   * Default: INTEGER and SET are 64 bits, REAL is a double.
//   * --int32: INTEGER and SET are 32 bits, REAL is a float. This matches
//     Niklaus Wirth's 32-bit RISC5 machine, the target of Project Oberon,
//     the operating system whose modules (project-oberon/*.Mod) we compile
//     into the bare-metal kernel. Those modules depend on 32-bit sizes in
//     their record layouts, disk format and arithmetic (e.g. overflow
//     wrap-around), so the kernel build uses this mode.
//
// In --int32 mode a test program must not turn an address into an INTEGER
// (SYSTEM.ADR, ORD of a pointer): these tests run as normal macOS or Linux
// processes, whose addresses lie above 4 GiB and would be truncated. Test
// address arithmetic in the default mode instead.

#include <catch2/catch_test_macros.hpp>
#include "lexer.hpp"
#include "parser.hpp"
#include "codegen.hpp"
#include "link.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

// mkdtemp (POSIX): <stdlib.h> per the standard, but macOS only declares it
// in <unistd.h> under strict -std=c++20.
#include <stdlib.h>
#include <unistd.h>

#ifndef TEST_MODULE_DIR
#define TEST_MODULE_DIR "tests"
#endif
#ifndef OBERON_RUNTIME_LIB
#error "OBERON_RUNTIME_LIB must be defined by CMake"
#endif

namespace {

// A uniquely named temporary directory that is deleted, with its contents,
// when the object is destroyed.
//
// Interim wrapper: std::filesystem (C++17) has temp_directory_path() but no
// way to create a unique directory, and no RAII owner for one. Replace this
// class with the standard facility if a WG21 proposal for one is adopted.
class TempDir {
  public:
    explicit TempDir(const std::string& prefix) {
        std::string tmpl = (std::filesystem::temp_directory_path() / (prefix + "XXXXXX")).string();
        if (::mkdtemp(tmpl.data()) == nullptr)
            throw std::runtime_error("mkdtemp failed for " + tmpl);
        path_ = tmpl;
    }
    ~TempDir() {
        std::error_code ec; // never throw from a destructor
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    const std::filesystem::path& path() const {
        return path_;
    }

  private:
    std::filesystem::path path_;
};

// This process's scratch directory, created on first use and deleted when
// the process exits. Each process gets its own: ctest runs every test case
// as a separate process, and they must not overwrite each other's files.
const std::filesystem::path& scratchDir() {
    static const TempDir dir("oberonc_run_tests_");
    return dir.path();
}

// Compiles one module to `objPath`. Imports are looked up in `modulePaths`.
// With `initOnly`, the module body becomes <Name>_init() instead of
// oberon_main(), as for an imported module. Throws on a compile error.
void compileModule(const std::string& src, bool int32, bool initOnly,
                   std::span<const std::string> modulePaths, const std::string& objPath) {
    Lexer lex(src, "<test>");
    Parser parser(lex);
    Module mod = parser.parseModule();
    CodeGen cg(mod.name);
    cg.setModulePaths(modulePaths);
    cg.setModuleInitOnly(initOnly);
    cg.setInt32(int32);
    cg.generate(mod);
    cg.writeObject(objPath);
}

// Compiles and runs `src` (feeding it `input` on stdin); returns its stdout,
// or "COMPILE ERROR: …". `libs` are the sources of modules `src` imports.
// Each is saved as <Name>.Mod, where the compiler finds its interface, then
// compiled on its own and linked in, as the oberonc driver does.
std::string run(const std::string& src, bool int32, const std::string& input = "",
                std::initializer_list<std::string> libs = {}) {
    static int counter = 0;
    std::string stem =
        (scratchDir() / ("prog" + std::to_string(counter++) + (int32 ? "_32" : "_64"))).string();
    std::filesystem::path modDir = stem + "_mods";
    std::vector<std::string> objs{stem + ".o"};
    try {
        std::filesystem::create_directories(modDir);
        std::vector<std::string> libNames;
        for (const std::string& lib : libs) {
            Lexer lex(lib, "<test lib>");
            Parser parser(lex);
            libNames.push_back(parser.parseModule().name);
            std::ofstream(modDir / (libNames.back() + ".Mod")) << lib;
        }
        const std::array<std::string, 2> paths{modDir.string(), TEST_MODULE_DIR};
        compileModule(src, int32, false, paths, objs[0]);
        size_t i = 0;
        for (const std::string& lib : libs) {
            objs.push_back((modDir / (libNames[i++] + ".o")).string());
            compileModule(lib, int32, true, paths, objs.back());
        }
    } catch (const std::runtime_error& e) {
        return std::string("COMPILE ERROR: ") + e.what();
    }
    // Link exactly as the oberonc driver does.
    if (std::system(linkCommand(objs, OBERON_RUNTIME_LIB, stem).c_str()) != 0)
        return "LINK ERROR";

    std::string out;
    std::ofstream(stem + ".in") << input;
    FILE* p = popen(("\"" + stem + "\" < \"" + stem + ".in\"").c_str(), "r");
    if (!p)
        return "RUN ERROR";
    std::array<char, 256> buf{};
    while (size_t n = fread(buf.data(), 1, buf.size(), p))
        out.append(buf.data(), n);
    int rc = pclose(p);
    if (rc != 0)
        out += "[exit " + std::to_string(rc) + "]";
    return out;
}

} // namespace

TEST_CASE("Run: DIV and MOD round toward negative infinity", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR a, b: INTEGER;
BEGIN a := -7; b := 2;
  Out.Int(a DIV b, 0); Out.Int(a MOD b, 3);
  a := 7; b := -2;
  Out.Int(a DIV b, 3); Out.Int(a MOD b, 3);
  Out.Int((-8) DIV 4, 3); Out.Int((-8) MOD 4, 3); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "-4  1 -4 -1 -2  0\n");
}

TEST_CASE("Run: --int32 INTEGER wraps at 32 bits and literals are 32-bit", "[run][int32]") {
    const char* src = R"(MODULE T; IMPORT Out;
CONST Mark = 9B1EA38DH;
VAR x: INTEGER; a: ARRAY 2 OF INTEGER;
BEGIN x := 7FFFFFFFH; INC(x); Out.Int(x, 0);
  a[0] := Mark; Out.Int(ORD(a[0] = Mark), 2); Out.Int(ORD(Mark < 0), 2); Out.Ln
END T.)";
    CHECK(run(src, true) == "-2147483648 1 1\n");
}

TEST_CASE("Run: BYTE, CHAR and BOOLEAN widen without sign extension", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR b, c: BYTE; ch: CHAR; t: BOOLEAN;
BEGIN b := 200; c := 100; Out.Int(b + 1, 0); Out.Int(b * c, 6);
  t := TRUE; Out.Int(ORD(t), 2);
  ch := 0C8X; Out.Int(ORD(ch), 4); Out.Int(ORD(ch > "a"), 2);
  IF b >= 80H THEN Out.String(" hi") END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "201 20000 1 200 1 hi\n");
}

TEST_CASE("Run: SET operations, including complement and typed VAL", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
VAR s, u: SET; i: INTEGER;
BEGIN s := {1, 3}; u := SYSTEM.VAL(SET, 4) + s; Out.Int(ORD(u), 0);
  Out.Int(ORD(s / {1}), 3); Out.Int(ORD(s - {3}), 3); Out.Int(ORD(s * {3, 5}), 3);
  INCL(s, 4); EXCL(s, 1); Out.Int(ORD(s), 3);
  i := 2; s := {i .. 4}; Out.Int(ORD(s), 3);
  IF 3 IN s THEN Out.String(" in") END;
  u := {0 .. 31}; IF (-u) * {0 .. 31} = {} THEN Out.String(" ok") END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "14  8  2  8 24 28 in ok\n");
}

TEST_CASE("Run: --int32 LSL/ASR/ROR use 32-bit words and counts mod 32", "[run][int32]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR x, k: INTEGER;
BEGIN x := 1; Out.Int(LSL(x, 31), 0); Out.Int(ASR(-8, 1), 3);
  Out.Int(ROR(x, 1), 12); k := 24; Out.Int(ASR(256, -k), 2);
  Out.Int(LSL(255, -k), 6); Out.Ln
END T.)";
    CHECK(run(src, true) == "-2147483648 -4 -2147483648 1 65280\n");
}

TEST_CASE("Run: & and OR short-circuit", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE P = POINTER TO R; R = RECORD x: INTEGER END;
VAR p: P;
BEGIN p := NIL;
  IF (p # NIL) & (p.x = 1) THEN Out.String("bad") ELSE Out.String("and") END;
  IF (p = NIL) OR (p.x = 1) THEN Out.String(" or") END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "and or\n");
}

TEST_CASE("Run: pointer and procedure value parameters pass the value", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE P = POINTER TO R; R = RECORD x: INTEGER END;
  Proc = PROCEDURE (q: P);
VAR p: P; f: Proc;
PROCEDURE Set(q: P); BEGIN q.x := 5 END Set;
PROCEDURE Call(g: Proc; q: P); BEGIN g(q) END Call;
BEGIN NEW(p); p.x := 0; Set(p); Out.Int(p.x, 0);
  f := Set; p.x := 0; Call(f, p); Out.Int(p.x, 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "5 5\n");
}

TEST_CASE("Run: string comparison, assignment and literal LEN", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR a, b: ARRAY 16 OF CHAR;
PROCEDURE Len(s: ARRAY OF CHAR): INTEGER; BEGIN RETURN LEN(s) END Len;
PROCEDURE Copy(s: ARRAY OF CHAR; VAR d: ARRAY OF CHAR); BEGIN d := s END Copy;
BEGIN a := "Oberon"; b := "System";
  IF a < b THEN Out.String("lt") END;
  b := a; IF a = b THEN Out.String(" eq") END;
  IF a # "Oberon10" THEN Out.String(" ne") END;
  Copy("Fonts", b); Out.String(" "); Out.String(b);
  Out.Int(Len("abc"), 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "lt eq ne Fonts 4\n");
}

TEST_CASE("Run: IS and type CASE use dynamic types", "[run][rtti]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE Msg = RECORD END;
  AMsg = RECORD (Msg) a: INTEGER END;
  BMsg = RECORD (Msg) b: INTEGER END;
  CMsg = RECORD (BMsg) c: INTEGER END;
  Obj = POINTER TO ObjDesc; ObjDesc = RECORD END;
  Sub = POINTER TO SubDesc; SubDesc = RECORD (ObjDesc) v: INTEGER END;
VAR am: AMsg; cm: CMsg; o: Obj; s: Sub;
PROCEDURE Handle(VAR M: Msg);
BEGIN
  IF M IS AMsg THEN Out.String("A") ELSIF M IS BMsg THEN Out.String("B") ELSE Out.String("?") END;
  CASE M OF CMsg: Out.Int(M.c, 2) | AMsg: Out.Int(M.a, 2) END
END Handle;
PROCEDURE Forward(VAR M: Msg); BEGIN Handle(M) END Forward;
BEGIN am.a := 1; cm.c := 3;
  Handle(am); Out.String(" "); Forward(cm);
  NEW(s); s.v := 7; o := s;
  IF o IS Sub THEN Out.String(" sub") END;
  NEW(o); IF ~(o IS Sub) THEN Out.String(" base") END;
  o := NIL; IF ~(o IS Sub) THEN Out.String(" nil") END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "A 1 B 3 sub base nil\n");
}

TEST_CASE("Run: FOR loops on --int32 control variables", "[run][int32]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR i, s: INTEGER;
BEGIN s := 0; FOR i := 10 TO 0 BY -2 DO s := s + i END; Out.Int(s, 0);
  FOR i := 1 TO 3 DO Out.Int(i, 2) END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "30 1 2 3\n");
}

TEST_CASE("Run: In.Int/In.Real write only their (--int32-sized) variable", "[run][int32]") {
    const char* src = R"(MODULE T; IMPORT In, Out;
VAR a, b: INTEGER; x: REAL; c: INTEGER;
BEGIN b := 7; c := 9; In.Int(a); In.Real(x);
  Out.Int(a, 0); Out.Int(b, 2); Out.Int(FLOOR(x * 2.0), 2); Out.Int(c, 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w, "-42 2.5\n") == "-42 7 5 9\n");
}

TEST_CASE("Run: LEN of a named string constant includes its 0X", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
CONST msg = "hello";
PROCEDURE Count(s: ARRAY OF CHAR): INTEGER;
  VAR i: INTEGER;
BEGIN i := 0; WHILE (i < LEN(s)) & (s[i] # 0X) DO INC(i) END; RETURN i
END Count;
BEGIN Out.Int(LEN(msg), 0); Out.Int(Count(msg), 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "6 5\n");
}

TEST_CASE("Run: a type-guarded VAR record actual keeps its address and dynamic type",
          "[run][rtti]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE Msg = RECORD END;
  AMsg = RECORD (Msg) a: INTEGER END;
  BMsg = RECORD (AMsg) b: INTEGER END;
VAR bm: BMsg;
PROCEDURE SetA(VAR M: AMsg);
BEGIN M.a := 5; IF M IS BMsg THEN Out.String("B") END
END SetA;
PROCEDURE Handle(VAR M: Msg);
BEGIN SetA(M(AMsg))
END Handle;
BEGIN bm.a := 0; Handle(bm); Out.Int(bm.a, 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "B 5\n");
}

TEST_CASE("Run: string comparison stops at the array length", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE Rec = RECORD a: ARRAY 4 OF CHAR; x: CHAR; b: ARRAY 4 OF CHAR; y: CHAR END;
VAR r: Rec;
BEGIN r.a[0] := "a"; r.a[1] := "b"; r.a[2] := "c"; r.a[3] := "d"; r.x := "X";
  r.b[0] := "a"; r.b[1] := "b"; r.b[2] := "c"; r.b[3] := "d"; r.y := "Y";
  IF r.a = r.b THEN Out.String("eq") ELSE Out.String("ne") END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "eq\n");
}

TEST_CASE("Run: a type CASE with no matching arm executes nothing", "[run][rtti]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE Msg = RECORD END; AMsg = RECORD (Msg) END; BMsg = RECORD (Msg) END;
VAR bm: BMsg;
PROCEDURE Handle(VAR M: Msg);
BEGIN CASE M OF AMsg: Out.String("A") END; Out.String("done")
END Handle;
BEGIN Handle(bm); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "done\n");
}

TEST_CASE("Run: SYSTEM.PUT/GET/BIT/COPY access memory through ADR addresses", "[run][system]") {
    // Default mode only: ADR yields a host address (see the top of the file).
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
VAR x, y, i: INTEGER; ch: CHAR; t: BOOLEAN; a, d: ARRAY 4 OF INTEGER;
BEGIN x := 0; SYSTEM.PUT(SYSTEM.ADR(x), 1234); SYSTEM.GET(SYSTEM.ADR(x), y); Out.Int(y, 0);
  SYSTEM.PUT(SYSTEM.ADR(ch), "Q"); Out.Char(" "); Out.Char(ch);
  x := -1; t := FALSE; SYSTEM.PUT(SYSTEM.ADR(x), t); Out.Int(x, 5);
  x := 5; Out.Int(ORD(SYSTEM.BIT(SYSTEM.ADR(x), 0)), 2);
  Out.Int(ORD(SYSTEM.BIT(SYSTEM.ADR(x), 1)), 2); Out.Int(ORD(SYSTEM.BIT(SYSTEM.ADR(x), 2)), 2);
  FOR i := 0 TO 3 DO a[i] := (i + 1) * 10; d[i] := 0 END;
  SYSTEM.COPY(SYSTEM.ADR(a), SYSTEM.ADR(d), 3);
  Out.Int(d[0] + d[1] + d[2], 3); Out.Int(d[3], 2); Out.Ln
END T.)";
    // PUT of a BOOLEAN stores one byte (little-endian hosts): -1 becomes -256.
    CHECK(run(src, false) == "1234 Q -256 1 0 1 60 0\n");
}

TEST_CASE("Run: SYSTEM.ADR of a procedure and of a $hex$ byte string", "[run][system]") {
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
TYPE Proc = PROCEDURE;
VAR p: Proc; a: INTEGER; c: CHAR;
PROCEDURE Hi; BEGIN Out.String("hi") END Hi;
BEGIN p := SYSTEM.VAL(Proc, SYSTEM.ADR(Hi)); p;
  a := SYSTEM.ADR($4F4B00$); Out.Char(" ");
  SYSTEM.GET(a, c); WHILE c # 0X DO Out.Char(c); INC(a); SYSTEM.GET(a, c) END; Out.Ln
END T.)";
    CHECK(run(src, false) == "hi OK\n");
}

TEST_CASE("Run: SYSTEM.SIZE, SYSTEM.VAL bit patterns and SYSTEM.UML", "[run][system]") {
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
TYPE R = RECORD a: INTEGER; c: CHAR END; S = RECORD c: CHAR; a: INTEGER END;
VAR x: REAL; i: INTEGER;
BEGIN Out.Int(SYSTEM.SIZE(CHAR), 0); Out.Int(SYSTEM.SIZE(INTEGER), 2);
  Out.Int(SYSTEM.SIZE(R), 3); Out.Int(SYSTEM.SIZE(S), 3);
  x := 1.0; i := SYSTEM.VAL(INTEGER, x); Out.Int(i, 20);
  x := SYSTEM.VAL(REAL, i); Out.Int(FLOOR(x * 4.0), 2);
  Out.Int(SYSTEM.UML(10000H, 30000H), 2); Out.Ln
END T.)";
    // Record sizes include the target's alignment padding (NEW allocates
    // SIZE bytes, so they must match the layout the code is emitted with).
    CHECK(run(src, false) == "1 8 16 16 4607182418800017408 4 3\n");
    CHECK(run(src, true) == "1 4  8  8          1065353216 4 3\n");
}

TEST_CASE("Run: REPEAT runs its body at least once; WHILE with ELSIF", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR i, n: INTEGER;
BEGIN i := 0; REPEAT INC(i) UNTIL i >= 5; Out.Int(i, 0);
  n := 0; REPEAT INC(n) UNTIL TRUE; Out.Int(n, 2);
  i := 0; n := 0;
  REPEAT INC(i); IF ODD(i) THEN INC(n) END UNTIL (i = 9) OR (n > 10); Out.Int(n, 2);
  i := 0; n := 0;
  WHILE i < 3 DO INC(i) ELSIF n < 2 DO INC(n) END; Out.Int(i * 10 + n, 3); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "5 1 5 32\n");
}

TEST_CASE("Run: integer and CHAR CASE with label lists, ranges and constants", "[run]") {
    // Oberon-07 labels are integers, strings or qualidents, so negative
    // labels must be named constants.
    const char* src = R"(MODULE T; IMPORT Out;
CONST Max = 100; M3 = -3; M1 = -1;
VAR i: INTEGER;
PROCEDURE Kind(i: INTEGER): INTEGER;
  VAR k: INTEGER;
BEGIN
  CASE i OF
    0: k := 0
  | 1, 3, 5: k := 1
  | 6 .. 9, 20: k := 2
  | M3 .. M1: k := 3
  | Max: k := 4
  END;
  RETURN k
END Kind;
PROCEDURE Class(c: CHAR): INTEGER;
  VAR k: INTEGER;
BEGIN
  CASE c OF
    "a" .. "z": k := 1
  | "A" .. "Z": k := 2
  | "0" .. "9", "_": k := 3
  | 0X: k := 4
  END;
  RETURN k
END Class;
BEGIN
  Out.Int(Kind(0), 0); Out.Int(Kind(3), 2); Out.Int(Kind(6), 2); Out.Int(Kind(9), 2);
  Out.Int(Kind(20), 2); Out.Int(Kind(-3), 2); Out.Int(Kind(-1), 2); Out.Int(Kind(Max), 2);
  Out.Int(Class("q"), 2); Out.Int(Class("Q"), 2); Out.Int(Class("7"), 2);
  Out.Int(Class("_"), 2); Out.Int(Class(0X), 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "0 1 2 2 2 3 3 4 1 2 3 3 4\n");
}

TEST_CASE("Run: constant expressions in CONST declarations and array lengths", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
CONST A = 10; B = A * 3 + 2; C = (-7) DIV 2; D = (-7) MOD 2; E = B - A DIV 3;
  F = -7 DIV 2; G = 7 MOD (-2);
  N = (A + 2) DIV 4; H = 0FFH; Neg = -H;
VAR arr: ARRAY N * 2 OF INTEGER; m: ARRAY A, N OF CHAR;
BEGIN Out.Int(B, 0); Out.Int(C, 3); Out.Int(D, 2); Out.Int(E, 3);
  Out.Int(LEN(arr), 2); Out.Int(LEN(m), 3); Out.Int(LEN(m[0]), 2);
  Out.Int(H, 4); Out.Int(Neg, 5); Out.Int(F, 3); Out.Int(G, 3); Out.Ln
END T.)";
    // DIV and MOD fold with floor division, as at run time; a leading minus
    // applies to the whole term, so F = -(7 DIV 2).
    for (bool w : {false, true})
        CHECK(run(src, w) == "32 -4 1 29 6 10 3 255 -255 -3 -1\n");
}

TEST_CASE("Run: ORD of a pointer is its address", "[run]") {
    // Default mode only (see the top of the file). The Bug 4 path: ORD(ptr)
    // passed where an INTEGER is expected.
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
TYPE P = POINTER TO R; R = RECORD x: INTEGER END;
VAR p, q: P;
PROCEDURE Show(a: INTEGER); BEGIN IF a # 0 THEN Out.String("addr") END END Show;
BEGIN NEW(p); q := p; Show(ORD(p));
  IF ORD(p) = ORD(q) THEN Out.String(" same") END;
  IF ORD(p) = SYSTEM.ADR(p.x) - 0 THEN Out.String(" field0") END;
  p := NIL; Out.Int(ORD(p), 2); Out.Ln
END T.)";
    CHECK(run(src, false) == "addr same field0 0\n");
}

TEST_CASE("Run: a module's own procedure shadows the built-in of that name", "[run][builtin]") {
    // A declaration shadows the built-in from where it is declared, so P,
    // above ABS, still gets the built-in. Same argument counts as the
    // built-ins (ABS, INC, ODD) and another (LEN).
    const char* src = R"(MODULE T; IMPORT Out;
VAR i: INTEGER;
PROCEDURE P(x: INTEGER): INTEGER; BEGIN RETURN ABS(x) END P;
PROCEDURE ABS(x: INTEGER): INTEGER; BEGIN RETURN 42 END ABS;
PROCEDURE INC(VAR x: INTEGER); BEGIN x := x + 10 END INC;
PROCEDURE ODD(x: INTEGER): INTEGER; BEGIN RETURN x * 2 END ODD;
PROCEDURE LEN(a, b: INTEGER): INTEGER; BEGIN RETURN a + b END LEN;
BEGIN Out.Int(P(-3), 0); Out.Int(ABS(-3), 3); i := 1; INC(i); Out.Int(i, 3);
  Out.Int(ODD(3) + 1, 2); Out.Int(LEN(2, 3), 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "3 42 11 7 5\n");
}

TEST_CASE("Run: ABS of INTEGER and REAL", "[run][builtin]") {
    const char* src = R"(MODULE T; IMPORT Out;
VAR i: INTEGER; r: REAL;
BEGIN i := -7; r := -2.5;
  Out.Int(ABS(i), 0); Out.Int(ABS(7), 2); Out.Int(ABS(0), 2);
  Out.Real(ABS(r), 5); Out.Real(ABS(1.5), 5); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "7 7 0  2.5  1.5\n");
}

TEST_CASE("Run: the SYSTEM stubs ADC SBC UML COND H REG LDREG and LED", "[run][builtin]") {
    // ADC and SBC are a plain add and subtract here; COND is FALSE, H and REG
    // are 0, and LDREG and LED do nothing.
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
BEGIN
  Out.Int(SYSTEM.ADC(2, 3), 0); Out.Int(SYSTEM.SBC(9, 4), 2);
  Out.Int(SYSTEM.UML(65536, 196608), 2);
  Out.Int(ORD(SYSTEM.COND(1)), 2); Out.Int(SYSTEM.H(1), 2); Out.Int(SYSTEM.REG(1), 2);
  SYSTEM.LDREG(1, 2); SYSTEM.LED(3); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "5 5 3 0 0 0\n");
}

TEST_CASE("Run: built-in function results inside larger expressions", "[run][builtin]") {
    // The result type of a built-in decides whether "-" and "+" are set or
    // number operations and whether "=" compares strings: each case here
    // must stay a number, character or BOOLEAN operation.
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
VAR i: INTEGER; s: SET; ok: BOOLEAN; ch: CHAR; a: ARRAY 4 OF BYTE;
BEGIN
  i := -ABS(-3); Out.Int(i, 0); Out.Int(ABS(-3) + 1, 3);
  Out.Real(-FLT(2), 5); Out.Real(FLT(3) / 2.0, 5);
  Out.Int(-LSL(1, 3), 4); Out.Int(-ASR(-16, 2), 3); Out.Int(-ROR(2, 1), 3);
  ok := CHR(65) = "A"; Out.Int(ORD(ok), 2); ch := CHR(66); Out.Char(ch);
  ok := ODD(3) = TRUE; Out.Int(ORD(ok), 2); ok := ~ODD(3); Out.Int(ORD(ok), 2);
  ok := SYSTEM.COND(0) = FALSE; Out.Int(ORD(ok), 2);
  Out.Int(LEN(a) + 1, 2); Out.Int(FLOOR(2.7) * 2, 2); Out.Int(-ORD("A"), 4);
  s := {1} + SYSTEM.VAL(SET, 4); Out.Int(SYSTEM.VAL(INTEGER, s), 3); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "-3  4   -2  1.5  -8  4 -1 1B 1 0 1 5 4 -65  6\n");
}

TEST_CASE("Run: a type guard used as a value inside a comparison", "[run]") {
    const char* src = R"(MODULE T; IMPORT Out;
TYPE B = POINTER TO BD; BD = RECORD END;
  D = POINTER TO DD; DD = RECORD (BD) x: INTEGER END;
VAR b: B; d: D;
BEGIN NEW(d); b := d;
  Out.Int(ORD(b(D) = d), 0); Out.Int(ORD(b(D) # NIL), 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "1 1\n");
}

TEST_CASE("Run: SYSTEM.VAL between integer types", "[run][builtin]") {
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
VAR b, c: BYTE; i: INTEGER;
BEGIN b := SYSTEM.VAL(BYTE, 300); Out.Int(b, 0);
  c := 200; i := SYSTEM.VAL(INTEGER, c); Out.Int(i, 4); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "44 200\n");
}

TEST_CASE("Run: SYSTEM memory access through BIT and hex byte literals", "[run][builtin]") {
    // 64-bit only: with --int32, SYSTEM.ADR is a 32-bit INTEGER and cannot
    // hold a hosted address (the kernel's addresses are below 4 GiB).
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM;
VAR k: INTEGER; b: BYTE;
BEGIN k := 5;
  Out.Int(ORD(SYSTEM.BIT(SYSTEM.ADR(k), 0)), 0); Out.Int(ORD(SYSTEM.BIT(SYSTEM.ADR(k), 1)), 2);
  Out.Int(ORD(SYSTEM.BIT(SYSTEM.ADR(k), 2) = TRUE), 2);
  SYSTEM.GET(SYSTEM.ADR($0a 1B ff$), b); Out.Int(b, 3);
  SYSTEM.GET(SYSTEM.ADR($0a 1B ff$) + 1, b); Out.Int(b, 3);
  SYSTEM.GET(SYSTEM.ADR($0a 1B ff$) + 2, b); Out.Int(b, 4); Out.Ln
END T.)";
    CHECK(run(src, false) == "1 0 1 10 27 255\n");
}

TEST_CASE("Run: records without a type name", "[run]") {
    // RECORD ... END written in a variable declaration gets an anonymous
    // LLVM struct; its fields must keep their own sizes and offsets.
    const char* src = R"(MODULE T; IMPORT Out;
VAR g: RECORD c: CHAR; i: INTEGER; r: REAL; b: BOOLEAN END;
PROCEDURE P;
  VAR l: RECORD b: BYTE; n: INTEGER; s: SET END;
BEGIN l.b := 200; l.n := -5; l.s := {1, 3};
  Out.Int(l.b, 0); Out.Int(l.n, 3); Out.Int(ORD(3 IN l.s), 2)
END P;
BEGIN g.c := "x"; g.i := 123456; g.r := 2.5; g.b := TRUE;
  Out.Char(g.c); Out.Int(g.i, 7); Out.Int(FLOOR(g.r * 2.0), 2); Out.Int(ORD(g.b), 2);
  Out.Char(" "); P; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "x 123456 5 1 200 -5 1\n");
}

TEST_CASE("Run: constants of every type keep their type and value", "[run][import]") {
    // BOOLEAN, SET, REAL and CHAR constants, defined from literals, other
    // constants and operators: at module level, in a procedure and imported.
    // A BOOLEAN read as an INTEGER would make ORD(TRUE) -1, and a SET typed
    // INTEGER would make * a multiplication.
    const char* lib = R"(MODULE L;
CONST T* = TRUE; S* = {1, 3}; R* = 2.5; C* = "Z";
END L.)";
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM, L;
CONST t = TRUE; u = t; nb = ~FALSE; both = t & ~nb; lt = 1 < 2;
  s = {1, 2} + {4}; s2 = s - {1}; full = -{};
  r = 1.5 * 2.0; half = r / 6.0;
  c = "A"; c2 = c; cle = c < "B";
  n = 7 DIV 2; m = (-7) MOD 2; in = 2 IN s;
VAR ch: ARRAY 2 OF CHAR;
PROCEDURE P;
  CONST ls = {3} + {5}; lb = ~t; lr = 2.0 * r;
BEGIN Out.Int(SYSTEM.VAL(INTEGER, ls * {3}), 4); Out.Int(ORD(lb), 4); Out.Int(FLOOR(lr), 4)
END P;
BEGIN
  Out.Int(ORD(t), 4); Out.Int(ORD(u), 4); Out.Int(ORD(nb), 4); Out.Int(ORD(both), 4);
  Out.Int(ORD(lt), 4); Out.Int(SYSTEM.VAL(INTEGER, s), 4); Out.Int(SYSTEM.VAL(INTEGER, s2), 4);
  Out.Int(SYSTEM.VAL(INTEGER, full), 4); Out.Int(FLOOR(r), 4); Out.Int(FLOOR(half * 10.0), 4);
  Out.Int(ORD(c), 4); Out.Int(ORD(c2), 4); Out.Int(ORD(cle), 4);
  Out.Int(n, 4); Out.Int(m, 4); Out.Int(ORD(in), 4);
  P;
  Out.Int(ORD(L.T), 4); Out.Int(SYSTEM.VAL(INTEGER, L.S), 4); Out.Int(FLOOR(L.R * 2.0), 4);
  Out.Int(ORD(L.C), 4); ch := "Z"; IF ch = L.C THEN Out.String(" eq") END; Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w, "", {lib}) ==
              "   1   1   1   0   1  22  20  -1   3   5  65  65   1   3   1"
              "   1   8   0   6   1  10   5  90 eq\n");
}

TEST_CASE("Run: built-in functions of constants are constants", "[run]") {
    // At module level and in a procedure; # of a NaN is FALSE, as at run time.
    const char* src = R"(MODULE T; IMPORT Out;
CONST k = ORD("A"); eot = CHR(4); a = ABS(-3); o = ODD(3); f = FLT(2); fl = FLOOR(2.5);
  sh = LSL(1, 4); sa = ASR(-16, 2); ro = ROR(2, 1); ra = ABS(-1.5);
  nan = 0.0 / 0.0; ne = nan # nan; ob = ORD(1.5); on = ORD(NIL);
VAR x: REAL; arr: ARRAY 7 OF CHAR;
PROCEDURE P; CONST lk = ORD(CHR(66)) + 1; ln = LEN(arr); BEGIN Out.Int(lk, 4); Out.Int(ln, 2) END P;
BEGIN
  Out.Int(k, 4); Out.Int(ORD(eot), 4); Out.Int(a, 4); Out.Int(ORD(o), 4); Out.Int(FLOOR(f), 4);
  Out.Int(fl, 4); Out.Int(sh, 4); Out.Int(sa, 4); Out.Int(ro, 4); Out.Int(FLOOR(ra * 2.0), 4);
  Out.Int(ORD(ne), 4); x := 0.0; x := x / x; Out.Int(ORD(x # x), 4); P;
  x := 1.5; Out.Int(ORD(ob = ORD(x)), 2); Out.Int(on, 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w) == "  65   4   3   1   2   2  16  -4   1   3   0   0  67 7 1 0\n");
}

TEST_CASE("Run: an imported LEN constant does not stop the importer", "[run][import]") {
    // L2's constant names X, which T does not import: it is left out of
    // T's view of L2 (a known limit), not an error in T.
    const char* x = R"(MODULE X;
VAR buf*: ARRAY 5 OF CHAR;
END X.)";
    const char* l2 = R"(MODULE L2; IMPORT X;
CONST N* = LEN(X.buf); M* = 3;
END L2.)";
    const char* src = R"(MODULE T; IMPORT Out, L2;
BEGIN Out.Int(L2.M, 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w, "", {x, l2}) == " 3\n");
}

TEST_CASE("Run: the most negative INTEGER DIV -1 folds as at run time", "[run]") {
    // It wraps to itself; the remainder is 0.
    const char* src = R"(MODULE T; IMPORT Out;
CONST m = -9223372036854775807 - 1; q = m DIV (-1); r = m MOD (-1);
BEGIN Out.Int(ORD(q = m), 2); Out.Int(r, 2); Out.Ln
END T.)";
    CHECK(run(src, false) == " 1 0\n");
}

TEST_CASE("Run: string NIL and SIZE constants and fields named like constants", "[run][import]") {
    // r.name is the field, not the constant name; an imported string constant
    // is copied whole; SYSTEM.SIZE, NIL and string comparisons are constants
    // at module level.
    const char* lib = R"(MODULE L;
CONST Msg* = "hello, world of constants";
END L.)";
    const char* src = R"(MODULE T; IMPORT Out, SYSTEM, L;
CONST name = "X"; sz = SYSTEM.SIZE(INTEGER); n = NIL; eq = "ab" = "ab"; lt = "ab" < "b";
  e0 = 0X = ""; sub = {1} <= {1, 2}; sup = {1} >= {1, 2};
TYPE R = RECORD name: ARRAY 8 OF CHAR END; P = POINTER TO R;
VAR r: R; s: ARRAY 8 OF CHAR; m: ARRAY 32 OF CHAR; p: P;
BEGIN
  r.name := "hello"; s := "X";
  IF s = r.name THEN Out.String("wrong") ELSE Out.String("field") END;
  s := r.name; Out.String(" "); Out.String(s);
  m := L.Msg; Out.String(" "); Out.String(m);
  Out.Int(sz DIV SYSTEM.SIZE(INTEGER), 2); p := n; IF p = NIL THEN Out.String(" nil") END;
  Out.Int(ORD(eq), 2); Out.Int(ORD(lt), 2); Out.Int(ORD(e0), 2); Out.Int(ORD(sub), 2);
  Out.Int(ORD(sup), 2); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w, "", {lib}) == "field hello hello, world of constants 1 nil 1 1 1 1 0\n");
}

TEST_CASE("Run: a qualified name is a constant only of a module this one imports",
          "[run][import]") {
    // L is loaded only because L2 imports it: in T, L.C is the field of the
    // variable L, not a constant. L2's own constant may name L's.
    const char* lib = R"(MODULE L;
CONST C* = "Z";
END L.)";
    const char* lib2 = R"(MODULE L2; IMPORT L;
CONST D* = L.C;
END L2.)";
    const char* src = R"(MODULE T; IMPORT Out, L2;
VAR L: RECORD C: CHAR END;
PROCEDURE P; CONST k = L.C; END P;
END T.)";
    for (bool w : {false, true}) {
        CHECK(run(src, w, "", {lib, lib2}) ==
              "COMPILE ERROR: codegen: CONST k is not a constant expression");
        CHECK(run(R"(MODULE T; IMPORT Out, L2;
VAR L: RECORD C: CHAR END;
BEGIN
  L.C := "Q"; IF L.C = "Q" THEN Out.String("field") END; Out.Int(ORD(L2.D), 3); Out.Ln
END T.)",
                  w, "", {lib, lib2}) == "field 90\n");
    }
}

TEST_CASE("Run: an imported module's constants, types, variables and procedures", "[run][import]") {
    const char* lib = R"(MODULE L; IMPORT Out;
CONST Max* = 10; Twice* = Max * 2;
TYPE Point* = RECORD x*, y*: INTEGER END;
  List* = POINTER TO Node; Node* = RECORD val*: INTEGER; next*: List END;
  BinOp* = PROCEDURE (a, b: INTEGER): INTEGER;
VAR count*: INTEGER; origin*: Point; buf*: ARRAY Max OF CHAR;
PROCEDURE Add*(a, b: INTEGER): INTEGER; BEGIN INC(count); RETURN a + b END Add;
PROCEDURE Move*(VAR p: Point; dx: INTEGER); BEGIN p.x := p.x + dx; INC(count) END Move;
PROCEDURE Push*(VAR l: List; v: INTEGER);
  VAR n: List; BEGIN NEW(n); n.val := v; n.next := l; l := n END Push;
PROCEDURE Show*(s: ARRAY OF CHAR); BEGIN Out.String(s) END Show;
BEGIN count := 100; origin.x := 3; origin.y := 4; buf := "lib"
END L.)";
    const char* src = R"(MODULE T; IMPORT Out, L;
VAR p: L.Point; l: L.List; f: L.BinOp; a: ARRAY L.Max OF INTEGER; s: INTEGER;
BEGIN
  Out.Int(L.Max, 0); Out.Int(L.Twice, 3); Out.Int(LEN(a), 3);
  Out.Int(L.count, 4); Out.Int(L.origin.x + L.origin.y, 2);
  L.Show(" "); L.Show(L.buf);
  Out.Int(L.Add(2, 3), 2);
  p := L.origin; L.Move(p, 10); Out.Int(p.x, 3); Out.Int(L.origin.x, 2);
  l := NIL; L.Push(l, 1); L.Push(l, 2); s := 0;
  WHILE l # NIL DO s := s * 10 + l.val; l := l.next END; Out.Int(s, 3);
  f := L.Add; Out.Int(f(40, 2), 3);
  L.count := L.count + 1000; Out.Int(L.count, 5); Out.Ln
END T.)";
    for (bool w : {false, true})
        CHECK(run(src, w, "", {lib}) == "10 20 10 100 7 lib 5 13 3 21 42 1103\n");
}

TEST_CASE("Run: imported modules are initialised before the modules that import them",
          "[run][import]") {
    // As in Project Oberon's Modules.Load: a module's imports are loaded and
    // their bodies run before its own body. Each body runs once.
    const char* b = R"(MODULE B; IMPORT Out;
VAR n*: INTEGER;
BEGIN n := 7; Out.String("B")
END B.)";
    const char* a = R"(MODULE A; IMPORT Out, B;
VAR m*: INTEGER;
BEGIN m := B.n + 1; Out.String("A")
END A.)";
    // T imports A only, so B is a transitive import. U imports B before A,
    // V after A, and W under another name: B is still initialised once.
    const char* t = R"(MODULE T; IMPORT Out, A;
BEGIN Out.Int(A.m, 2); Out.Ln
END T.)";
    const char* u = R"(MODULE U; IMPORT Out, B, A;
BEGIN Out.Int(A.m, 2); Out.Int(B.n, 2); Out.Ln
END U.)";
    const char* v = R"(MODULE V; IMPORT Out, A, B;
BEGIN Out.Int(A.m, 2); Out.Int(B.n, 2); Out.Ln
END V.)";
    const char* x = R"(MODULE W; IMPORT Out, A, X := B;
BEGIN Out.Int(A.m, 2); Out.Int(X.n, 2); Out.Ln
END W.)";
    for (bool w : {false, true}) {
        CHECK(run(t, w, "", {b, a}) == "BA 8\n");
        CHECK(run(u, w, "", {b, a}) == "BA 8 7\n");
        CHECK(run(v, w, "", {b, a}) == "BA 8 7\n");
        CHECK(run(x, w, "", {b, a}) == "BA 8 7\n");
    }
}

TEST_CASE("Codegen: each imported module is listed once and after its own imports",
          "[run][import]") {
    // The driver compiles and links every module in loadedUserModules(), and
    // oberon_main initialises them in this order.
    std::filesystem::path dir = scratchDir() / "import_order";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "B.Mod") << "MODULE B; VAR n*: INTEGER; END B.";
    std::ofstream(dir / "A.Mod") << "MODULE A; IMPORT B; VAR m*: INTEGER; END A.";
    for (std::string_view imports : {"A", "B, A", "A, B", "A, X := B", "Y := A, B"}) {
        std::string src = std::format("MODULE T; IMPORT {}; END T.", imports);
        INFO(src);
        Lexer lex(src, "<test>");
        Parser parser(lex);
        Module mod = parser.parseModule();
        CodeGen cg(mod.name);
        cg.setModulePaths(std::array{dir.string()});
        cg.generate(mod);
        std::vector<std::string> names;
        for (const auto& [alias, name] : cg.loadedUserModules())
            names.push_back(name);
        CHECK(names == std::vector<std::string>{"B", "A"});
    }
}
