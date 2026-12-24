#include <catch2/catch_test_macros.hpp>
#include "lexer.hpp"
#include "parser.hpp"
#include "codegen.hpp"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <string>
#include <fstream>
#include <sstream>

#include <sys/wait.h>
#include <unistd.h>

// The directory that holds TypeExporter.Mod and other test fixture modules.
// Injected by CMake so the tests work regardless of working directory.
#ifndef TEST_MODULE_DIR
#define TEST_MODULE_DIR "tests"
#endif

// -----------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------

// Compile an Oberon source string, searching modDir for imports.
// Returns "" on success, or the exception message on failure.
static std::string tryCompile(const std::string& src, const std::string& modDir = TEST_MODULE_DIR) {
    try {
        Lexer lex(src, "<test>");
        Parser parser(lex);
        Module mod = parser.parseModule();
        CodeGen cg(mod.name);
        cg.setModulePaths(std::array<std::string, 1>{modDir});
        cg.generate(mod);
        return "";
    } catch (const std::runtime_error& e) {
        // ParseError derives from std::runtime_error; catches both.
        return e.what();
    }
}

// Compile an Oberon source string AND verify the resulting LLVM module.
//
// tryCompile() above only calls CodeGen::generate(), which builds IR but
// never runs llvm::verifyModule — only writeIR() does. The real `oberonc`
// CLI always calls writeIR() or writeObject() after generate(), so a codegen
// bug that builds invalid IR (e.g. a type-mismatched store) can pass every
// tryCompile()-based test while still failing on a real module. Use this
// helper for tests asserting that emitted IR is actually valid.
//
// The emitted text is also parsed back, as llc does, so IR that the
// verifier accepts but the IR parser rejects fails here too.
static std::string tryCompileVerify(const std::string& src,
                                    const std::string& modDir = TEST_MODULE_DIR) {
    try {
        Lexer lex(src, "<test>");
        Parser parser(lex);
        Module mod = parser.parseModule();
        CodeGen cg(mod.name);
        cg.setModulePaths(std::array<std::string, 1>{modDir});
        cg.generate(mod);
        std::string ir; // null-terminated, as the IR parser requires
        llvm::raw_string_ostream os(ir);
        cg.writeIR(os); // throws std::runtime_error on verification failure
        os.flush();

        llvm::LLVMContext ctx;
        llvm::SMDiagnostic diag;
        llvm::MemoryBufferRef buf(ir, "<test.ll>");
        if (!llvm::parseIR(buf, diag, ctx)) {
            std::string msg;
            llvm::raw_string_ostream ms(msg);
            diag.print("<test.ll>", ms);
            return ms.str();
        }
        return "";
    } catch (const std::runtime_error& e) {
        return e.what();
    }
}

// Run tryCompileVerify(src) in a forked child process. With an
// assertion-enabled LLVM build, invalid IR can abort the process inside
// LLVM instead of throwing; the fork confines that to the one test. Returns ""
// on success, otherwise the child's error text (sent back through a pipe)
// or a description of how the child died.
static std::string tryCompileVerifyInChild(const std::string& src) {
    int fds[2];
    if (pipe(fds) != 0)
        return "pipe() failed";
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return "fork() failed";
    }
    if (pid == 0) {
        // Child: never return into Catch2, whatever happens. Restore the
        // default handlers Catch2 replaced, so a crash here just ends the
        // child instead of printing a second Catch2 report.
        for (int sig : {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE})
            std::signal(sig, SIG_DFL);
        close(fds[0]);
        auto report = [&](const std::string& msg) {
            const char* p = msg.data();
            size_t left = msg.size();
            while (left > 0) {
                ssize_t w = write(fds[1], p, left);
                if (w <= 0)
                    break;
                p += w;
                left -= static_cast<size_t>(w);
            }
        };
        int code = 2;
        try {
            std::string err = tryCompileVerify(src);
            report(err);
            code = err.empty() ? 0 : 1;
        } catch (const std::exception& e) {
            report(std::string("uncaught exception: ") + e.what());
        } catch (...) {
            report("uncaught non-standard exception");
        }
        _exit(code);
    }
    // Parent: drain the pipe before waiting, so a long message can't block
    // the child on a full pipe.
    close(fds[1]);
    std::string out;
    std::array<char, 4096> buf{};
    ssize_t n = 0;
    while ((n = read(fds[0], buf.data(), buf.size())) > 0 || (n < 0 && errno == EINTR))
        if (n > 0)
            out.append(buf.data(), static_cast<size_t>(n));
    close(fds[0]);
    int status = 0;
    pid_t waited = 0;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != pid)
        return "waitpid() failed";
    if (WIFSIGNALED(status))
        return "compile crashed with signal " + std::to_string(WTERMSIG(status)) +
               (out.empty() ? "" : ": " + out);
    if (!WIFEXITED(status))
        return "child ended abnormally";
    if (WEXITSTATUS(status) != 0)
        return out.empty() ? "child exited with status " + std::to_string(WEXITSTATUS(status))
                           : out;
    return "";
}

static std::string readFile(const std::string& path) {
    std::ifstream f(path);
    if (!f)
        return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// -----------------------------------------------------------------------
// Sanity: the test fixture module itself must compile cleanly.
// -----------------------------------------------------------------------
TEST_CASE("TypeExporter fixture compiles", "[codegen][import]") {
    std::string src = readFile(std::string(TEST_MODULE_DIR) + "/TypeExporter.Mod");
    REQUIRE_FALSE(src.empty()); // fixture file must exist
    auto err = tryCompile(src);
    CHECK(err.empty());
}

// -----------------------------------------------------------------------
// loadModuleInterface: exported types must be available in the importing
// module's type namespace.
//
// All tests below use TypeExporter.Mod (see tests/TypeExporter.Mod):
//   TYPE Point*     = RECORD x*, y*: INTEGER END;
//        PointPtr*  = POINTER TO Point;
//        Point3D*   = RECORD (Point) z*: INTEGER END;
//        (* PrivateHelper — not exported *)
// -----------------------------------------------------------------------

TEST_CASE("loadModuleInterface: exported record type usable in VAR declaration",
          "[codegen][import]") {
    // VAR r: TypeExporter.Point  must resolve the imported record type.
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TypeExporter;
  VAR r: TypeExporter.Point;
BEGIN
END Importer.
)");
    CHECK(err.empty());
}

TEST_CASE("loadModuleInterface: exported pointer type usable in VAR declaration",
          "[codegen][import]") {
    // VAR p: TypeExporter.PointPtr  must resolve the imported pointer type.
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TypeExporter;
  VAR p: TypeExporter.PointPtr;
BEGIN
END Importer.
)");
    CHECK(err.empty());
}

TEST_CASE("loadModuleInterface: imported type usable as procedure parameter type",
          "[codegen][import]") {
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TypeExporter;
  PROCEDURE UsePoint(p: TypeExporter.PointPtr);
  BEGIN
  END UsePoint;
BEGIN
END Importer.
)");
    CHECK(err.empty());
}

TEST_CASE("loadModuleInterface: imported type usable as procedure return type",
          "[codegen][import]") {
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TypeExporter;
  PROCEDURE MakePoint(): TypeExporter.PointPtr;
  BEGIN
    RETURN NIL
  END MakePoint;
BEGIN
END Importer.
)");
    CHECK(err.empty());
}

TEST_CASE("loadModuleInterface: imported type usable as record extension base",
          "[codegen][import]") {
    // RECORD (TypeExporter.Point) needs the base type to be resolvable.
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TypeExporter;
  TYPE Extended* = RECORD (TypeExporter.Point)
    z*: INTEGER
  END;
BEGIN
END Importer.
)");
    CHECK(err.empty());
}

TEST_CASE("loadModuleInterface: import alias resolves types correctly", "[codegen][import]") {
    // IMPORT TE := TypeExporter — alias "TE" is used to reference the types.
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TE := TypeExporter;
  VAR p: TE.PointPtr;
BEGIN
END Importer.
)");
    CHECK(err.empty());
}

TEST_CASE("loadModuleInterface: non-exported type is NOT importable", "[codegen][import]") {
    // PrivateHelper is defined in TypeExporter but not exported (no *).
    // Trying to use it in an importing module must fail.
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT TypeExporter;
  VAR h: TypeExporter.PrivateHelper;
BEGIN
END Importer.
)");
    CHECK_FALSE(err.empty());
    CHECK(err.find("unknown type") != std::string::npos);
}

TEST_CASE("loadModuleInterface: missing import module compiles without crash",
          "[codegen][import]") {
    // Importing a module whose .Mod file doesn't exist should not crash —
    // loadModuleInterface silently skips missing modules.
    // Type resolution errors will surface only if the missing types are used.
    auto err = tryCompile(R"(
MODULE Importer;
  IMPORT NonExistentModule;
  VAR x: INTEGER;
BEGIN
END Importer.
)");
    // Should succeed — x is INTEGER (local), NonExistentModule types are unused
    CHECK(err.empty());
}

// -----------------------------------------------------------------------
// CHAR literals: single-char strings and hex char constants must be
// emitted as i8 values, not as global string pointers.
//
// The critical case is CONST declarations: "versionkey = 1X" and
// "sentinel = "O"" were previously registered as TypeKind::String
// (global ptr), causing icmp i8 vs ptr verifier failures when
// compared against a CHAR variable.
// -----------------------------------------------------------------------

TEST_CASE("Char literal: hex char constants 0AX-0EX in direct comparison", "[codegen][char]") {
    auto err = tryCompile(R"(
MODULE CharTest;
  VAR ch: CHAR;
BEGIN
  IF ch = 0AX THEN END;
  IF ch = 0BX THEN END;
  IF ch = 0CX THEN END;
  IF ch = 0DX THEN END;
  IF ch = 0EX THEN END;
END CharTest.
)");
    CHECK(err.empty());
}

TEST_CASE("Char literal: single-char strings A-E in direct comparison", "[codegen][char]") {
    auto err = tryCompile(R"(
MODULE CharTest;
  VAR ch: CHAR;
BEGIN
  IF ch = "A" THEN END;
  IF ch = "B" THEN END;
  IF ch = "C" THEN END;
  IF ch = "D" THEN END;
  IF ch = "E" THEN END;
END CharTest.
)");
    CHECK(err.empty());
}

TEST_CASE("Char literal: hex char CONST used in comparison (was i8 vs ptr bug)",
          "[codegen][char]") {
    // CONST with hex char must be registered as CHAR (i8), not String (ptr).
    // Before fix: genConstDecls stored 1X as a GlobalVariable (String),
    // producing "icmp eq i8 %ch, ptr @.str" which fails LLVM verification.
    auto err = tryCompile(R"(
MODULE CharTest;
  CONST versionkey = 1X; nl = 0AX; cr = 0DX; eof = 0X;
  VAR ch: CHAR;
BEGIN
  IF ch = versionkey THEN END;
  IF ch # nl THEN END;
  IF ch = cr THEN END;
  IF ch = eof THEN END;
END CharTest.
)");
    CHECK(err.empty());
}

TEST_CASE("Char literal: single-char string CONST used in comparison (was i8 vs ptr bug)",
          "[codegen][char]") {
    // CONST with single-char string must also be registered as CHAR (i8).
    auto err = tryCompile(R"(
MODULE CharTest;
  CONST sentinel = "O"; dot = "."; space = " ";
  VAR ch: CHAR;
BEGIN
  IF ch = sentinel THEN END;
  IF ch # dot THEN END;
  IF ch = space THEN END;
END CharTest.
)");
    CHECK(err.empty());
}

TEST_CASE("Char literal: assigned to CHAR variable", "[codegen][char]") {
    auto err = tryCompile(R"(
MODULE CharTest;
  CONST cr = 0DX;
  VAR ch: CHAR;
BEGIN
  ch := "A";
  ch := 0AX;
  ch := cr;
  ch := 0X;
END CharTest.
)");
    CHECK(err.empty());
}

TEST_CASE("Char literal: passed as CHAR procedure argument", "[codegen][char]") {
    // Char literal or const passed to a CHAR parameter must emit i8, not ptr.
    auto err = tryCompile(R"(
MODULE CharTest;
  CONST nl = 0AX;
  PROCEDURE Eat(c: CHAR);
  BEGIN
  END Eat;
BEGIN
  Eat("A");
  Eat(0DX);
  Eat(nl);
  Eat("E");
END CharTest.
)");
    CHECK(err.empty());
}

// -----------------------------------------------------------------------
// Bug 8: whole-array `:=` assignment must copy bytes, not a decayed pointer.
//
// genExpr's designator path decays a fixed array to a pointer to its first
// element — correct for an open-array actual parameter, wrong as the plain
// RHS of `:=`. Found compiling project-oberon/Modules.Mod
// (`importing := name`). Uses tryCompileVerify() because the defect builds
// "successfully" under generate() alone. (It was found under typed-pointer
// LLVM 14, where only llvm::verifyModule caught the type mismatch.)
// -----------------------------------------------------------------------

TEST_CASE("Array assignment: fixed ARRAY OF CHAR copies bytes, not a pointer", "[codegen][array]") {
    auto err = tryCompileVerify(R"(
MODULE ArrayAssignTest;
  VAR src, dst: ARRAY 8 OF CHAR;
BEGIN
  dst := src
END ArrayAssignTest.
)");
    CHECK(err.empty());
}

TEST_CASE("Array assignment: open-array parameter copied into fixed-size global",
          "[codegen][array]") {
    // Mirrors project-oberon/Modules.Mod — "importing := name" where `name`
    // is an open-array parameter and `importing` a fixed ARRAY 8 OF CHAR.
    auto err = tryCompileVerify(R"(
MODULE ArrayAssignTest2;
  VAR importing: ARRAY 8 OF CHAR;
  PROCEDURE SetImporting(name: ARRAY OF CHAR);
  BEGIN
    importing := name
  END SetImporting;
BEGIN
END ArrayAssignTest2.
)");
    CHECK(err.empty());
}

// -----------------------------------------------------------------------
// Bug 9: CASE type-guard field access on a narrowed VAR parameter must not
// abort the process.
//
// Inside a CASE branch, genCase narrows Symbol::type to the branch's type,
// but Symbol::llvmVal still points to the base type. A field access in the
// branch must cast that pointer to the narrowed type first; otherwise the
// field GEP uses the larger, derived struct type on a pointer to the base
// struct. Found in project-oberon/Oberon.Mod's HandleFiller.
//
// Under typed-pointer LLVM 14 the VAR-parameter case tripped an assertion
// in LLVM's inline IRBuilder code and aborted with SIGABRT, and the pointer
// case emitted IR that the IR parser rejected. With opaque pointers the
// tests check that the narrowed field access still compiles to valid IR.
// The compile runs in a forked child so an abort fails only this test.
// -----------------------------------------------------------------------

TEST_CASE("CASE type guard: field access on narrowed VAR parameter does not abort",
          "[codegen][case]") {
    std::string src = R"(
MODULE TypeGuardCaseTest;
  TYPE Base = RECORD END;
       Derived = RECORD (Base) x: INTEGER END;
  PROCEDURE Handle(VAR M: Base);
  BEGIN
    CASE M OF
    Derived: M.x := 1
    END
  END Handle;
BEGIN
END TypeGuardCaseTest.
)";
    auto err = tryCompileVerifyInChild(src);
    INFO(err);
    CHECK(err.empty());
}

TEST_CASE("CASE type guard: field access on narrowed POINTER variable does not abort",
          "[codegen][case]") {
    // Same bug through a pointer: `p.x` is an implicit deref then field
    // access (the qualident `r.x` path in genAddr).
    std::string src = R"(
MODULE TypeGuardCasePtrTest;
  TYPE Base = POINTER TO BaseDesc;
       BaseDesc = RECORD END;
       Derived = POINTER TO DerivedDesc;
       DerivedDesc = RECORD (BaseDesc) x: INTEGER END;
  PROCEDURE Handle(p: Base);
  BEGIN
    CASE p OF
    Derived: p.x := 1
    END
  END Handle;
BEGIN
END TypeGuardCasePtrTest.
)";
    auto err = tryCompileVerifyInChild(src);
    INFO(err);
    CHECK(err.empty());
}

TEST_CASE("CASE type guard: a branch with several type labels is rejected", "[codegen][case]") {
    // Oberon-07 (and Wirth's ORP) allow one type per type-CASE branch.
    // Accepting "D1, D2:" would give m one static type (D1) in the branch
    // while it might hold a D2, silently addressing D2's fields with D1's
    // layout.
    auto err = tryCompile(R"(
MODULE TypeCaseMultiLabel;
  TYPE Base = RECORD END;
       D1 = RECORD (Base) a: CHAR; f: INTEGER END;
       D2 = RECORD (Base) f: INTEGER END;
  PROCEDURE Handle(VAR m: Base);
  BEGIN
    CASE m OF
    D1, D2: m.f := 1
    END
  END Handle;
BEGIN
END TypeCaseMultiLabel.
)");
    INFO(err);
    CHECK(err.find("one type") != std::string::npos);
}

TEST_CASE("CASE type guard: record label on a pointer variable is rejected", "[codegen][case]") {
    // Treating p as a record would write p.x into p's own stack slot.
    auto err = tryCompile(R"(
MODULE TypeCaseKindA;
  TYPE Base = POINTER TO BaseDesc;
       BaseDesc = RECORD END;
       DerivedDesc = RECORD (BaseDesc) x: INTEGER END;
  PROCEDURE Handle(p: Base);
  BEGIN
    CASE p OF
    DerivedDesc: p.x := 1
    END
  END Handle;
BEGIN
END TypeCaseKindA.
)");
    INFO(err);
    CHECK(err.find("same kind") != std::string::npos);
}

TEST_CASE("CASE type guard: pointer label on a record variable is rejected", "[codegen][case]") {
    auto err = tryCompile(R"(
MODULE TypeCaseKindB;
  TYPE Base = POINTER TO BaseDesc;
       BaseDesc = RECORD END;
       Derived = POINTER TO DerivedDesc;
       DerivedDesc = RECORD (BaseDesc) x: INTEGER END;
  PROCEDURE Handle(VAR m: BaseDesc);
  BEGIN
    CASE m OF
    Derived: m.x := 1
    END
  END Handle;
BEGIN
END TypeCaseKindB.
)");
    INFO(err);
    CHECK(err.find("same kind") != std::string::npos);
}

TEST_CASE("Type guard: record guard in expression position emits valid IR", "[codegen][case]") {
    // v(T) as a whole value reads the variable with T's layout, so the
    // address must be cast to T first. Same defect class as Bug 9.
    auto err = tryCompileVerifyInChild(R"(
MODULE ExprGuardTest;
  TYPE Base = RECORD END;
       Derived = RECORD (Base) x: INTEGER END;
  PROCEDURE Handle(VAR m: Base);
    VAR d: Derived;
  BEGIN
    d := m(Derived)
  END Handle;
BEGIN
END ExprGuardTest.
)");
    INFO(err);
    CHECK(err.empty());
}

TEST_CASE("Type guard: a parenthesised type is not a guard", "[codegen][case]") {
    // selector = "(" qualident ")": m((Derived)) is a call with the argument
    // (Derived), and m is not a procedure.
    auto err = tryCompile(R"(
MODULE ParenGuardTest;
  TYPE Base = RECORD END;
       Derived = RECORD (Base) x: INTEGER END;
  PROCEDURE Handle(VAR m: Base);
    VAR d: Derived;
  BEGIN
    d := m((Derived))
  END Handle;
BEGIN
END ParenGuardTest.
)");
    INFO(err);
    CHECK(err.contains("unknown procedure: m"));
}

// -----------------------------------------------------------------------
// Runtime type-test helpers (__oberon_is, __oberon_ptrtag) must emit IR
// that parses back. (Under typed-pointer LLVM 14 they needed a bitcast to
// i8** before each load, and llc-14 rejected Oberon/MenuViewers/TextFrames/
// Edit/System without it; with opaque pointers the load takes the ptr as is.)
// -----------------------------------------------------------------------

TEST_CASE("Type test: IS on records and pointers emits parseable IR", "[codegen][case]") {
    auto err = tryCompileVerifyInChild(R"(
MODULE IsTest;
  TYPE Base = POINTER TO BaseDesc;
       BaseDesc = RECORD END;
       Derived = POINTER TO DerivedDesc;
       DerivedDesc = RECORD (BaseDesc) x: INTEGER END;
  VAR p: Base; b: BOOLEAN;
  PROCEDURE Handle(VAR M: BaseDesc): BOOLEAN;
  BEGIN RETURN M IS DerivedDesc
  END Handle;
BEGIN
  b := p IS Derived
END IsTest.
)");
    INFO(err);
    CHECK(err.empty());
}

// -----------------------------------------------------------------------
// Built-ins and SYSTEM intrinsics: argument counts and argument errors.
// These pin today's behaviour, including the questionable parts noted
// below, so that refactoring the intrinsic dispatch changes none of it.
// -----------------------------------------------------------------------

// A module around one statement, with a variable of each kind the cases use.
static std::string inModule(std::string_view stmt) {
    return std::format("MODULE B; IMPORT SYSTEM;\n"
                       "TYPE P = POINTER TO RECORD END;\n"
                       "VAR i: INTEGER; s: SET; p: P; b: BOOLEAN; c: CHAR; a: ARRAY 3 OF INTEGER;\n"
                       "BEGIN {}\nEND B.",
                       stmt);
}

TEST_CASE("Built-ins: a call with too few or too many arguments is an ordinary call",
          "[codegen][builtin]") {
    // The built-in's handler checks the count and declines; the call then
    // fails as a call of an unknown procedure (a misleading message).
    struct Case {
        std::string_view stmt, name;
    };
    for (auto [stmt, name] : std::initializer_list<Case>{
             {"i := ABS()", "ABS"},
             {"i := ABS(1, 2)", "ABS"},
             {"b := ODD(1, 2)", "ODD"},
             {"i := LEN()", "LEN"},
             {"i := ORD()", "ORD"},
             {"i := ORD(1, 2)", "ORD"},
             {"c := CHR()", "CHR"},
             {"i := FLOOR()", "FLOOR"},
             {"i := FLT()", "FLT"},
             {"i := LSL(1)", "LSL"},
             {"i := LSL(1, 2, 3)", "LSL"},
             {"i := ASR(1)", "ASR"},
             {"i := ROR(1)", "ROR"},
             {"INC()", "INC"},
             {"DEC()", "DEC"},
             {"INCL(s)", "INCL"},
             {"EXCL(s)", "EXCL"},
             {"ASSERT()", "ASSERT"},
             {"NEW(p, p)", "NEW"},
             // LED(n) takes one argument, in parentheses, as in Wirth's ORP
             // (StandProc: Check(ORS.lparen, "no ("); ORB: LED has 1 parameter).
             {"LED", "LED"},
             {"LED()", "LED"},
             {"LED(1, 2)", "LED"},
         }) {
        INFO(stmt);
        CHECK(tryCompile(inModule(stmt)) == std::format("codegen: unknown procedure: {}", name));
    }
}

TEST_CASE("Built-ins: LED(n) compiles", "[codegen][builtin]") {
    // A no-op on the hosted and bare-metal targets; Oberon.Mod and Kernel.Mod call it.
    CHECK(tryCompileVerify(inModule("LED(21H)")).empty());
}

TEST_CASE("Built-ins: extra arguments that are accepted and ignored", "[codegen][builtin]") {
    for (std::string_view stmt : {"INC(i, 1, 2)", "DEC(i, 1, 2)", "INCL(s, 1, 2)", "EXCL(s, 1, 2)",
                                  "ASSERT(TRUE, 1)", "i := LEN(a, 1)"}) {
        INFO(stmt);
        CHECK(tryCompileVerify(inModule(stmt)).empty());
    }
}

TEST_CASE("SYSTEM: intrinsics that check their argument count", "[codegen][builtin]") {
    struct Case {
        std::string_view stmt, error;
    };
    for (auto [stmt, error] : std::initializer_list<Case>{
             {"i := SYSTEM.ADR()", "SYSTEM.ADR requires one argument"},
             {"i := SYSTEM.SIZE()", "SYSTEM.SIZE requires one argument"},
             {"b := SYSTEM.BIT(1)", "SYSTEM.BIT requires two arguments"},
             {"i := SYSTEM.VAL(INTEGER)", "SYSTEM.VAL requires two arguments"},
             {"i := SYSTEM.ADC(1)", "SYSTEM.ADC requires two arguments"},
             {"i := SYSTEM.SBC(1)", "SYSTEM.SBC requires two arguments"},
             {"i := SYSTEM.UML(1)", "SYSTEM.UML requires two arguments"},
             {"SYSTEM.GET(1)", "SYSTEM.GET requires two arguments"},
             {"SYSTEM.PUT(1)", "SYSTEM.PUT requires two arguments"},
             {"SYSTEM.COPY(1, 2)", "SYSTEM.COPY requires three arguments"},
         }) {
        INFO(stmt);
        CHECK(tryCompile(inModule(stmt)) == std::format("codegen: {}", error));
    }
}

TEST_CASE("SYSTEM: COND H REG LDREG and LED accept any argument count", "[codegen][builtin]") {
    // These are stubs on the hosted and bare-metal targets and do not look
    // at their arguments.
    for (std::string_view stmt : {"b := SYSTEM.COND()", "i := SYSTEM.H()", "i := SYSTEM.H(1, 2)",
                                  "i := SYSTEM.REG()", "i := SYSTEM.REG(1, 2)", "SYSTEM.LDREG(1)",
                                  "SYSTEM.LDREG(1, 2, 3)", "SYSTEM.LED()", "SYSTEM.LED(1, 2)"}) {
        INFO(stmt);
        CHECK(tryCompileVerify(inModule(stmt)).empty());
    }
}

TEST_CASE("Built-ins and SYSTEM: argument errors", "[codegen][builtin]") {
    struct Case {
        std::string_view stmt, error;
    };
    for (auto [stmt, error] : std::initializer_list<Case>{
             {"INC(5)", "INC: first argument must be a variable"},
             {"DEC(5)", "DEC: first argument must be a variable"},
             {"INCL(5, 1)", "INCL: first argument must be a SET variable"},
             {"EXCL(5, 1)", "EXCL: first argument must be a SET variable"},
             {"NEW(i)", "NEW argument must be a POINTER type"},
             {"NEW(p^)", "NEW argument must be a POINTER type"},
             {"NEW(NIL)", "NEW requires a simple pointer variable"},
             {"NEW(ABS(p))", "NEW requires a simple pointer variable"},
             {"INC(ABS(i))", "INC: first argument must be a variable"},
             {"DEC(ABS(i))", "DEC: first argument must be a variable"},
             {"INCL(ABS(i), 1)", "INCL: first argument must be a SET variable"},
             {"EXCL(ABS(i), 1)", "EXCL: first argument must be a SET variable"},
             {"SYSTEM.GET(1, ABS(i))", "SYSTEM.GET second argument must be a variable"},
             {"i := SYSTEM.ADR(ABS(1))",
              "SYSTEM.ADR argument must be a variable, procedure, or hex byte literal"},
             {"i := SYSTEM.SIZE(Nope)", "SYSTEM.SIZE argument must be a type name"},
             {"i := SYSTEM.VAL(Nope, 1)", "SYSTEM.VAL first argument must be a type name"},
             {"SYSTEM.GET(1, 2)", "SYSTEM.GET second argument must be a variable"},
             {"i := SYSTEM.ADR(1)",
              "SYSTEM.ADR argument must be a variable, procedure, or hex byte literal"},
             {"SYSTEM.FOO(1)", "unknown SYSTEM procedure: FOO"},
             {"i := SYSTEM.FOO(1)", "unknown SYSTEM function: FOO"},
         }) {
        INFO(stmt);
        CHECK(tryCompile(inModule(stmt)) == std::format("codegen: {}", error));
    }
}

TEST_CASE("Built-ins: ASSERT accepts a condition that is not BOOLEAN", "[codegen][builtin]") {
    // There is no type check: an INTEGER condition is compared with 0.
    CHECK(tryCompileVerify(inModule("ASSERT(1)")).empty());
}
