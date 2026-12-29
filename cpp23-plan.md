# C++23 migration plan

Status: **in progress**: plan accepted 2026-12-08, phase 1a awaiting code review

Goal: build everything (oberonc, host runtime, tests, bare-metal runtime) as
C++23, replace raw loops with standard algorithms and ranges where that reads
better, then adopt C++23 language and library features across the codebase.
This pauses kernel bring-up work (compile-kernel-plan.md); that tracker gets
a one-line pointer here.

## Decisions (2026-12-08)

- **LLVM ≥ 18 is required.** The probe looks for LLVM 22 down to 18 and stops
  configure with a clear error for anything older. LLVM 14 support and its
  workarounds are removed.
- **The bare-metal runtime keeps `-nostdinc++`.** It moves to `-std=c++23`
  and takes C++23 *language* features only. Its raw loops stay, because
  `<algorithm>`/`<ranges>` aren't available there.
- **Commits:** phase 1 is one or two commits. Phases 2 and 3 get one commit
  per area (see the tables), each reviewed before it is committed.
- **All three phases finish before kernel work resumes** (2026-12-08).
- **macOS is out of scope here**; the user handles Mac issues separately.
  Phase 3 uses what GCC 14's libstdc++ provides.
- **Everything is tested**: every change comes with an automated test that
  fails before it and passes after, including the build-configuration
  changes (CTest label `build`).
- Every commit: clang-format 19, `-Werror` clean, full `ctest` (unit, hooks
  and both smoke tests) passes for x86_64 **and** aarch64 build trees.

## Toolchains after phase 1

| Host | oberonc / host runtime / tests | LLVM linked | bare-metal clang, llc, lld |
|---|---|---|---|
| Linux (Debian 13) | GCC 14.2, libstdc++ 14 | 19 (`/usr/lib/llvm-19`) | LLVM 19 |
| macOS (Apple Silicon) | AppleClang 21 (Xcode 26.5), libc++ | 19 (Homebrew `llvm@19`) | LLVM 19 (`llvm@19`, `lld@19`) |

Checked on Linux (2026-12-08): GCC 14 `-std=c++23` gives
`__cplusplus == 202302L`; `<expected>`, `<print>`, `views::enumerate` and
`if consteval` work; **`<mdspan>` is missing** (GCC 15). An LLVM 19 build
of the current tree passes 143/143 ctest, smoke tests included.
Clang 14 rejects `-std=c++23`.

**Not checked: macOS.** AppleClang's libc++ may lack some C++23 library
parts (`<print>`, `views::enumerate`, `ranges::fold_left`, …), depending on
the Xcode version. Phase 3 therefore uses only features available in **both**
GCC 14 libstdc++ and the Mac's libc++. The list in phase 3 is provisional
until it is checked on the Mac (open question 1).

---

## Phase 1: CMake → C++23, LLVM ≥ 18

### 1a. Build settings (one commit, `build:`)

Tests first, both failing before the change:
- `tests/test_cxx_standard.cpp` (or a case in an existing test file):
  `static_assert(__cplusplus >= 202302L)`. It fails to compile under C++20.
- The bare runtime: a `static_assert(__cplusplus >= 202302L)` in
  `runtime/compat_stdint.hpp` (included by every bare TU), so the kernel
  build fails under `-std=c++20`.
- LLVM floor: CTest `llvm_version_floor` (label `build`) configures the
  project afresh in a scratch directory with an LLVM < 18 and expects
  "oberonc needs LLVM 18 or newer". It is skipped when no such LLVM is
  installed.
- Compilers are checked at configure time, before the build system is
  generated (decided 2026-12-09: CMake picking a C++23 flag does not mean the
  compiler implements C++23; clang 14 gets `-std=c++2b`):
  - Host: `try_compile` of `tests/host_cxx23.cpp` with the project's
    settings (`__cplusplus >= 202302L`, `__STRICT_ANSI__`, deducing `this`).
    Failure stops configure, naming `CMAKE_CXX_COMPILER`; the compiler's
    output goes to `<build>/host_cxx23.log`. CTest `host_cxx23_floor`
    configures with `-DCMAKE_CXX_COMPILER=<clang++ 14>` and expects it.
  - Bare: `BARE_CXX` + `BARE_CXXFLAGS` `-fsyntax-only` on
    `tests/bare_cxx23.cpp` (deducing `this`, which clang 17 and older
    reject). Failure names `BARE_CXX` and leaves the kernel out, like a
    missing tool. CTest `bare_cxx23_floor` configures with LLVM 19 but
    `-DBARE_CXX=<clang++ 14>` (a stale cache) and expects it.
  - These replace the after-build checks (Catch2 `tests/test_build.cpp`,
    CTest `bare_cxx_standard`) and the clang-version comparison for
    `BARE_CXX`. Phase 3 adds the library features it adopts to the host
    probe.
- The LLVM floor is checked only at configure time (`FATAL_ERROR` on
  `LLVM_VERSION_MAJOR`, tested by `llvm_version_floor`). Decided 2026-12-09:
  no check in the code. The Catch2 case `Build: oberonc links LLVM 18 or
  newer` and a `static_assert` in `src/codegen.cpp` were both dropped,
  because they read the same value from the same install after configure
  had already passed, so they could never fail.

Changes:
- `CMakeLists.txt:7` `CMAKE_CXX_STANDARD 23` (CMake ≥ 3.20 knows `23`: bump
  `cmake_minimum_required` from 3.18 to 3.20, after checking the Mac's CMake).
  Add `set(CMAKE_CXX_EXTENSIONS OFF)` so it is `-std=c++23`, not `gnu++23`.
- `CMakeLists.txt:22-38` LLVM probe: newest first, the same version list and
  prefixes as `_bare_llvm_versions` (Homebrew `/opt/homebrew` and
  `/usr/local`, unversioned keg, `/usr/lib/llvm-N`). This closes the
  open item in compile-kernel-plan.md "LLVM probe only knows llvm@18 and
  llvm-14". After `find_package`:
  `if(LLVM_VERSION_MAJOR LESS 18) message(FATAL_ERROR …)`.
- `_bare_llvm_versions`: drop 14–17 (bare clang must take `-std=c++23`;
  clang 17 would too, but this keeps one floor everywhere).
- `CMakeLists.txt:402` bare flags `-std=c++23`.
- Existing build trees have `LLVM_DIR`, `BARE_*` cached at LLVM 14. The probe
  only runs `if(NOT LLVM_DIR)`, so an old tree keeps LLVM 14 and then hits
  the new FATAL_ERROR, whose message says to reconfigure with
  `-ULLVM_DIR -UBARE_CC -UBARE_CXX …` or use a fresh build directory. (You
  deleted `build/`, so this only affects other trees, such as on the Mac.)
- `build_kernel.sh`: check that it still reads the right tools from the cache
  (no version assumptions found so far).

### 1b. Drop LLVM 14 code (one commit, `refactor:`)

Dead code once LLVM ≥ 18 is required:
- `src/codegen.cpp:47-51, 90-95`: the `#if __has_include(<llvm/TargetParser/Host.h>)`
  branches keep only the LLVM 17+ side.
- Typed-pointer leftovers (LLVM 18 has only opaque pointers): `castAddrTo`
  (codegen_gen.cpp:63-71) and the `CreateBitCast(x, ptrTy())` calls
  (codegen_gen.cpp:322-374, 665, 696, 711, 727-728, 1573) are no-ops. Remove
  them, and `ptrTy()` becomes `b_->getPtrTy()`.
- Test comments about LLVM 14 (test_codegen.cpp:59, 422, 464, 599): keep the
  tests, rewrite the comments.
- Docs: CLAUDE.md (Linux host compiler line → C++23, the toolchain section,
  the "Debian's llvm-14 has no ld.lld" note), and the memory notes. (The
  compile-kernel-plan.md probe item was closed by 1a.)

Verification: the test suite is the safety net. IR output may change only by
losing redundant bitcasts. Smoke tests must still match the reference
desktop pixel for pixel.

---

## Parser follow-ups (before 2.2)

Moved here on 2026-12-21 from item 11 of the tracker in
compile-kernel-plan.md, so they land before 2.2 changes the same file.

The review confirmed a recursive-descent parser with one token of lookahead and no backtracking. Its main finding, a line-number check in `parseDesignator`, was fixed in 116cc1d, and the type guard description in `CLAUDE.md` in abd2577. Each item below is a separate change.

No change in behaviour:
- [x] **Stale parser code**: `parseSet()` is declared in `src/parser.hpp` but never defined or called (`parseFactor` parses sets inline). In `parseDesignator`, the "peek one more" comment describes a lookahead that doesn't happen, the `dot` variable is unused, and the branch for a missing identifier fills in `d` just before `errorExpected` throws.
- [x] **`CLAUDE.md` parser notes**: the `main.cpp` row says it only parses and prints a summary, but it also generates code and links an executable. The qualident note says only `p^.x` gives an unambiguous `FieldSelector`; `a[i].x`, `v(T).x` and the `.y` in `r.x.y` do too.

Changes what the compiler accepts, so each needs its own failing test first:
- [x] **Parenthesised type guard accepted**: `v((T)).x := 1` parses as a type guard, because `parseFactor` returns the inner expression of `( ... )` and the extra parentheses are lost. The grammar allows only `"(" qualident ")"`, so it should be a syntax error.
- [x] **Text after the final `.`**: `parseModule` consumes the closing `.` with `expect`, which fetches one more token. `END M. @` therefore fails with "unexpected character", while `END M. junk` is accepted. Decide whether to ignore everything after the `.` or reject any trailing token, then make both cases behave the same. **Decided 2026-12-22: ignore it, as the canonical Oberon compiler does:** it checks the period and lexes nothing past it.

---

## Phase 2: raw loops → standard library (hosted code only)

Rules:
- Replace a loop when an algorithm or view says the intent directly: `find`,
  `any_of`/`all_of`/`none_of`, `ranges::contains` (C++23), `count_if`,
  `transform`, `copy`, `fill`, `accumulate`/`ranges::fold_left` (C++23),
  `views::zip(views::iota(0uz), r)` (C++23) instead of index loops (not
  `views::enumerate`: the Mac's libc++ lacks it; see below),
  `views::reverse`, `views::split`, `std::erase_if`.
- **Keep** a loop when the algorithm version is harder to read: loops with
  several exits, loops that emit LLVM IR in a fixed order with side effects
  per step, lexer loops that track state (nested comments, whitespace),
  and parser `while (cur_ == …)` loops, which *are* the grammar's
  `{ … }` repetitions. Each kept loop is a judgement call that is visible in
  review.
- Lexer loops that only consume characters while a condition holds go through
  `Lexer::takeWhile` (changed in 2.1; this rule first said to keep them).
- Existing range-`for` loops (≈ 75) are fine as they are unless an algorithm
  is clearly better (for example a range-`for` that only searches).
- No behaviour changes. Tests come first only where a loop has no coverage
  (checked with the coverage build, `-DENABLE_COVERAGE=ON`, before touching
  the area).

| Commit | Files | Loops (raw / range-for) |
|---|---|---|
| 2.1 | `lexer.cpp` | 11 / 0 |
| 2.2 | `parser.cpp` | 27 / 2 |
| 2.3 | `codegen.cpp` | 41 / 37 |
| 2.4 | `codegen_gen.cpp` | 15 / 7 |
| 2.5 | `main.cpp`, `link.cpp`, `sema.hpp`, `runtime/oberon_runtime.cpp` (hosted) | 9 |
| 2.6 | tests (`test_run`, `test_runtime`, `test_codegen`, …) | 40 |

(Counted with a grep on 2026-12-08; the bare runtime's ≈ 55 loops are out of
scope.)

2.2 in detail (surveyed 2026-12-22, scope widened by the user the same
day): no loop in `parser.cpp` becomes an algorithm.
- Kept (counts after the change; before it, the selector loop and its
  `for` existed twice): the 21 grammar repetitions (`while (match(Comma))`,
  `while (kind() == Ident)`, …: each step parses a production and appends
  a node); the selector loop `while (true)` in `parseSelectors`; the 2
  type-guard loops in `parseFactor` and `parseStatement` (several exits,
  parsing side effects); the range-`for` that expands `a[i, j]` into one
  `IndexSelector` per index (`ranges::transform` into a `back_inserter` is
  longer; `append_range` is not confirmed in the Mac's libc++ 19).
- `std::visit` was considered for the parser and rejected (2026-12-22):
  the parser dispatches on `TokenKind`, an enum, and most decisions are
  `match()` yes/no tests. A token variant with ~60 alternatives would add
  machinery without changing the decisions, and LL(1) depends on one token
  of lookahead without backtracking, not on how the dispatch is written.
  `std::visit` belongs in the AST consumers (phase 3 items below).
- Instead, three helpers remove the parser's real boilerplate:
  - One selector loop: `parseDesignator` calls `parseSelectors` (formerly
    `parsePostSelectors`, an exact copy of its loop).
  - `makeNode<T>(loc)` for the 34 `make_unique<T>()` + `->loc = l` pairs,
    constrained by the concept `AstNode` (`ast.hpp`: default-constructible,
    `loc` is a `SourceLoc`) and `[[nodiscard]]`. Left out on purpose:
    `parseProcedureDeclaration`'s `make_shared<ProcDecl>()`, the only node
    the AST holds in a `shared_ptr`; one site does not justify a second
    helper.
  - `foldTypeGuard(d, args, context)` for the type-guard decision that
    `parseFactor` and `parseStatement` each had a copy of; `context` is an
    `enum class GuardContext { Expression, AssignTarget }`, not a `bool`.
- Tests first: coverage showed that `[` and `^` after a type guard were
  never parsed, so a test for `v(T)[i, j]^.x` and `w(T)[k]^` came before the
  merge. Verify with the byte-for-byte IR comparison used for 1b.

Also in 2.3 (added 2026-12-13, found while reviewing 1b), as its own
`refactor:` commit, separate from the loop changes:
- One `declareRuntime(name, ret, params)` helper for the runtime functions
  declared in `CodeGen::genImports`. Today `Oberon_NEW` and `Oberon_Trap`
  each repeat the `Function::Create` + `extFuncs_` code, `Out` and `In` each
  define their own `decl` lambda, and the `HAL` table has a fourth copy. This
  makes `Oberon_NEW` look as if it had special linkage; it does not (all are
  `ExternalLinkage`).
- Keep the one real difference, with a comment: `Oberon_NEW` and
  `Oberon_Trap` are always declared, because `NEW` and `ASSERT` are built-ins
  that need no `IMPORT`; `Out_*`, `In_*` and `HAL_*` are declared only when
  their module is imported.
- No behaviour change: verify with the byte-for-byte IR comparison used for
  1b, plus full ctest in both trees.

Alongside 2.4 (added 2026-12-13, found while reviewing 1b), as its own
`refactor:` commit, separate from the loop changes: dispatch tables for the
intrinsics and built-ins in `codegen_gen.cpp`.
- Replace the `if (d.ident == "…")` chains with `static constexpr` tables of
  name, argument count and pointer to member function, and one small
  `CodeGen` method per intrinsic. No Strategy class hierarchy: the set is
  fixed and the handlers have no state of their own.
- Four places: `genSysCallVal` (SYSTEM functions, about 160 lines, gains the
  most), `genSysCall` (SYSTEM procedures), the built-in procedures in
  `genCall` (`INC`, `DEC`, `INCL`, `EXCL`, `ASSERT`, `LED`, `NEW`) and the
  built-in functions (`ABS`, `ODD`, `LEN`, `ORD`, …). `INC`/`DEC` and
  `INCL`/`EXCL` are near-duplicates and can share a handler per pair.
- Keep today's argument-count behaviour: a built-in with the wrong count
  falls through to the normal call path, and some SYSTEM stubs (`COND`, `H`,
  `REG`) do not check their count. Before the change, add tests for any of
  these cases that have none.
- The result types are found by a separate set of name checks (near
  `codegen_gen.cpp:552`); decide then whether they belong in the same tables.
- Verify as for the 2.3 item: byte-for-byte IR comparison and full ctest in
  both trees.

---

## Phase 3: C++23 modernization

Candidate features, to be filtered by the macOS check (open question 1):

| Feature | Where it likely helps |
|---|---|
| `std::expected` | Error paths that throw `std::runtime_error` and catch it in the caller (sema/codegen lookups, `main.cpp` file handling). `ParseError` stays an exception. |
| `std::print` / `std::println` | `main.cpp` and diagnostics output now using `std::cout <<`/`std::format` |
| Deducing `this` | Paired const/non-const accessors; AST visitors |
| `std::to_underlying` | `static_cast<int>(TokenKind…)` and similar enum casts |
| `std::unreachable()` | After exhaustive `switch`es on `TokenKind`/`TypeKind` |
| `if consteval`, `constexpr` improvements | Lexer tables, `tokenKindName()` |
| `std::string::contains`, `starts_with` (C++20) | String checks with `find(...) != npos` |
| `std::ranges::to` | Building containers from views (also used by phase 2) |
| `[[assume]]` | Bare runtime only, where it measurably helps; otherwise not used |
| `auto(x)`, `z`/`uz` literals, multidimensional `operator[]` | Where they make something clearer; not applied everywhere just because they exist |
| `std::visit` with an "overloaded" lambda set (added 2026-12-22) | Selectors are already a `std::variant`, but codegen tests them one by one with `get_if`/`holds_alternative` (10 places, `codegen_gen.cpp`). A visit also makes the compiler report a missed selector kind. |

**Separate item, to evaluate (added 2026-12-22):** make `Expr` and `Stmt`
variants (or give them a visitor) instead of class hierarchies identified
with `dynamic_cast` (22 in `codegen.cpp`, 51 in `codegen_gen.cpp`, 1 in
the parser). Codegen would then fail to compile when it misses a node kind.
It touches the AST, the parser and codegen, so it is a design change of its
own: write a short proposal (cost, ordering against phase 3) before any
code, and decide whether it belongs in this plan.

Bare runtime: language features only (`std::unreachable` etc. need headers,
so no).

Commits are split by area as in phase 2: lexer/parser/AST, codegen,
main/link/sema, host runtime, bare runtime, tests.

---

## Built-ins as in the canonical compiler (decided 2026-12-24, before the 2.4 procedures table)

The canonical Oberon compiler (revised until 2020) is newer than the report
(Revision 1.10.2013 / 3.5.2016). Decision: oberonc follows the compiler's
behaviour throughout, the report only where the compiler is silent; our
code, comments and commits describe the behaviour in our own words and do
not quote or cite its source. The `[builtin]` tests of `2551eb5` pinned
some deviations; each is its own `fix:` commit with a failing test first,
before the built-in procedures table, so no table records a deviation:

1. [x] `LED` takes one argument, in parentheses (`6618700`).
   - [x] Found on the way: a module's own procedure shadows the built-in of
     that name, from its heading on (`c83a12c`).
2. [x] Argument counts as in the canonical compiler: `LEN` 1, `INCL`/`EXCL`
   2, `ASSERT` 1, `SYSTEM.COND`/`H`/`REG` 1 and a constant, `SYSTEM.LDREG`
   2 (`SYSTEM.LED` 1 until fix 5 removes it). `INC`/`DEC` keep accepting
   extra arguments, as there. A wrong count, or a missing "(" on a built-in
   procedure, is now an error for every built-in instead of falling through
   to an ordinary call ("unknown procedure: X"), with informative messages
   (the user's choice): "INCL requires 2 arguments", "INC requires at
   least 1 argument" (digits: simpler than words, user 2026-12-25).
3. [ ] `ASSERT` requires a BOOLEAN. **Moved to the semantic analyzer**
   (step 5, `semantic-analysis-plan.md`; decided 2026-12-27). The codegen
   check and its test are kept on the local branch `wip/assert-boolean`;
   the test becomes the analyzer's acceptance test. Its check trusts
   `exprType`, which exposed two older typing bugs:
   - [x] Constants are folded according to their type (`foldConst`): an
     alias of a BOOLEAN constant was the INTEGER -1, a local constant not
     folded was typed INTEGER, a module-level one not folded (SET, REAL,
     BOOLEAN expressions) was dropped without a word, and an imported
     non-INTEGER constant was left out. `foldConst` also folds the
     built-in functions of constants (ABS, ODD, ORD, CHR, FLT, FLOOR, LSL,
     ASR, ROR; ORD of a REAL is its bit pattern, of NIL 0), LEN of an
     array of fixed length, `SYSTEM.SIZE`, NIL, string comparisons and set
     inclusion.
     One rule at every level: a constant that `foldConst` cannot fold (a
     parameter, an address, operands of mixed types) is an error. A
     qualified name is a constant only if its qualifier is a module this
     one imports (an imported module's own imports while its constants
     are folded): `r.name` used to fall back to a constant `name` (wrong
     code in string comparisons and copies). Imported string constants
     are copied whole. Known limits, for the semantic analysis pass:
     an imported module's constants are folded in the importer's
     context (its `SYSTEM` alias, its scopes, before the imported
     module's types exist), so for example an imported
     `SYSTEM.SIZE(T)` constant is left out unless the importer imports
     `SYSTEM` under the same name, and an imported `LEN` constant is
     always left out; an imported module's own import
     aliases (`IMPORT F := Files`) are not honoured; `evalConstInt`
     (array lengths, CASE labels) is still integer-only, still has the
     bare-name fallback, and divides the most negative INTEGER by -1 in
     C++ (undefined; a trap on x86_64); `SYSTEM.VAL` of a constant is
     not a constant.
   - [ ] `exprType` finds a called procedure through the scopes, not by its
     global name (a shadowing parameter; same-named nested procedures).
     This is fix B. **Moved to the semantic analyzer** (step 1 resolves
     names through the scopes, step 2 gives every call its type).
4. [ ] `SYSTEM.VAL(T, x)` may not widen: `T`'s size must not exceed `x`'s.
   **Moved to the semantic analyzer** (step 5, with the target
   description's sizes).
5. [ ] `ADC`, `SBC`, `UML` and `LED` are predeclared built-ins; there is no
   `SYSTEM.ADC`/`SBC`/`UML`/`LED`.
6. [ ] `UML`'s result: an unsigned multiplication should give the low word
   as its result and leave the high word in H; oberonc returns the high
   word. Check the RISC5 specification first.

Not pinned, for later:
- `PACK`, `UNPK` and `SYSTEM.LDPSR` are missing: codegen handlers, added
  to the built-in tables (after fixes 5 and 6).
- `NEW` accepts a pointer to a non-record, and `LEN` accepts a string
  constant: type checks, in the semantic analyzer (step 5).
- A body can call one of the module's own procedures declared after it
  (the canonical compiler requires the declaration first; `declareProcs`
  enters a whole level before any body): a name rule, in the semantic
  analyzer (step 1).

## Semantic analysis pass (proposal, added 2026-12-25)

oberonc has no semantic analysis: lexer → parser → codegen, and names,
types and constant values are worked out while code is generated, only
where codegen needs them; each new check exposed another approximation.
The proposal, reviewed 2026-12-27, with a migration in IR-identical
steps and the decisions settled in review, is in
`semantic-analysis-plan.md`: a separate
pass (`OberonSemanticAnalyzer`) with a real symbol table and symbol
files, replacing the re-parse of imported sources. Fixes B, 3 and 4
above moved into the pass (decided 2026-12-27), as did the checks under
"Not pinned".

Order of the remaining work:
1. Fixes 5 and 6 (codegen-side built-ins).
2. The 2.4 built-in procedures table (stash "built-in procedures table
   (WIP)": drop its `withoutParentheses`, use `refersToUniverse` and fix
   2's counts), then `PACK`, `UNPK` and `SYSTEM.LDPSR`.
3. 2.5 and 2.6.
4. The Expr/Stmt variants proposal (the analyzer's step 0).
5. The analyzer's steps 1–6, including fixes B, 3 and 4.
6. Phase 3.

## Trusting the generated code (added 2026-12-23, after 2.4)

Raised while reviewing the 2.4 tables, with Thompson's "Reflections on
Trusting Trust" in mind: the SYSTEM intrinsics (`PUT`, `GET`, `COPY`, `ADR`)
are raw memory access in a kernel without protection, so what oberonc emits
for them must be checkable. The table safeguards (`IntrinsicArgs`, unique
names) and the `[builtin]` tests guard against mistakes; anyone who can edit
a table can edit a handler. Two items, each its own commit, after 2.4 so
they do not mix with the refactor:

1. **Compare the output of two host compilers** (Wheeler's diverse
   double-compiling, in the form we can do now). CI already builds oberonc
   with GCC 14 (Debian) and AppleClang (macOS). Each job emits the IR of the
   22 test and Project Oberon modules, 64-bit and `--int32`, and a final job
   requires the two sets to be identical. A difference means a
   miscompilation or tampering in one host toolchain (or code whose output
   depends on the host, which is a bug too). Needs a CI change, reviewed on
   its own.
2. **Reference IR in the repository**, like `po_desktop.png`: the
   byte-for-byte comparison used for every phase 2 refactor becomes a CTest
   against checked-in `.ll` files, with an `update_ir_reference` target. Any
   change to generated code then shows up as a diff in review. Cost: the
   reference changes with every intended codegen change.

---

## Open questions

None. (Answered 2026-12-08: the Mac is handled separately; the LLVM floor
gets automated CTests; all phases finish before kernel work.)

## Progress

- [x] 1a build settings: committed 2026-12-09 as 7507031. Implemented
  2026-12-08. The 5 new tests failed before the change (C++20, LLVM 14,
  clang 14), and 6 pass after it. Full ctest 149/149 in both the x86_64
  (`build/`) and aarch64 (`build_aarch64/`) trees, smoke tests included;
  `-Werror` clean; `build_kernel.sh` checked. Review 2026-12-09: compiler checks moved to
  configure time (see 1a tests); `host_cxx23_floor` and the reworded
  `bare_cxx23_floor` failed first, then passed. Full ctest 146/146 in both
  trees.
- [x] 1b drop LLVM 14: implemented 2026-12-10. Removed the three
  `__has_include` LLVM 14 branches, `castAddrTo`, 13 pointer-to-pointer
  `CreateBitCast` calls (the 4 REAL↔INTEGER bit casts stay), the
  pointer-to-pointer branch of `coerce`, and every typed
  `PointerType::get(T, 0)` (deprecated in newer LLVM). Unlike the plan,
  `ptrTy()` stays as the one helper (now `PointerType::get(ctx_, 0)`)
  rather than becoming `b_->getPtrTy()` at 20 call sites. Test comments
  rewritten. Verified: the IR of the 6 test modules (64-bit and `--int32`)
  and the 14 Project Oberon modules is byte-for-byte identical before and
  after (26 files); full ctest 159/159 in both trees, smoke tests included;
  `-Werror` clean. Rebuilt from scratch and reviewed 2026-12-13, 159/159 in
  both trees again.
- [x] 2.1 `lexer.cpp`: implemented 2026-12-13, reviewed 2026-12-15. Of the
  11 loops, 6 became `takeWhile(std::predicate<char> auto)`, 3 went with the
  unused `scanNumber()`, and 2 stay (whitespace, nested comments). 5 new
  tests, passing before and after. Old and new lexer give identical tokens,
  locations and errors on every `.Mod` file and 300,000 random inputs; full
  ctest 164/164 in both trees.
- [x] macOS check (2026-12-19): AppleClang 21 builds everything with LLVM 19
  and LLVM 18, 164/164 in both trees. Homebrew ships `ld.lld` separately
  (`lld@19`), so the kernel build took llvm@18's linker; the tool search now
  looks in `lld@N` and warns about tools from another LLVM version (CTests
  `bare_tools_match_llvm`, `bare_tools_version_mismatch`). The Mac's libc++
  lacks `views::enumerate`, `views::chunk` and `<generator>`; it has
  `<expected>`, `<print>`, `views::zip`, `ranges::to`, `fold_left`,
  `contains`, `to_underlying`, `unreachable` and `<mdspan>`.
- [x] `views::enumerate` (2026-12-19): dropped from phase 2, because neither
  AppleClang 21 nor libc++ 19 has it (GCC 14 and 16 do). Configure reports
  `std::views::enumerate: available` or `not available`
  (`tests/cxx23_enumerate.cpp`, CTest `host_enumerate_report`). **With each
  new clang or Xcode, check that line**; adopt `enumerate` once every host
  compiler has it, and then add it to `tests/host_cxx23.cpp`.
- [x] `fix:` a REAL with no digit after `E` (`1.0E`) is accepted; it must be
  an error (found in 2.1; own commit, failing test first). Implemented
  2026-12-21: the lexer throws `<file>:<line>:<col>: missing digit in scale
  factor` at the literal's start. The new test (5 inputs, signs included)
  failed before and passes after; full ctest 168/168 in both trees.
- [x] parser follow-ups (4 commits, before 2.2): stale code; `CLAUDE.md`
  notes; `v((T)).x`; text after the final `.` (ignored, as the
  canonical compiler does; decided 2026-12-22). Stale code done 2026-12-22: `parseSet()`
  declaration removed; the qualident branch of `parseDesignator` uses
  `match(Dot)`, without the unused `dot`, the wrong comment or the dead
  assignments; a new test pins its error message (passes before and after);
  full ctest 169/169 in both trees. `CLAUDE.md` notes done 2026-12-22
  (checked against `main.cpp` and `parsePostSelectors`). `v((T))` done
  2026-12-22: `Expr::parenthesized`, set by `parseFactor`, stops the
  parser's two guard foldings and codegen's `typeGuardOf()` (`a := m((T))`
  was still a guard there). New tests: 6 parser inputs and 1 codegen case
  failed before and pass after; `P((x))`/`F((x))` stay calls. Full ctest
  172/172 in both trees. Text after the final `.` done 2026-12-22:
  `parseModule` checks the `.` without `advance()`, so nothing after it is
  lexed. The new test (7 tails, 5 of them lexer errors) failed for those 5
  before and passes after; full ctest 173/173 in both trees.
- [x] 2.2 `parser.cpp`: implemented 2026-12-22 (see "2.2 in detail"). No
  loop became an algorithm; `parseSelectors`, `makeNode`/`AstNode` and
  `foldTypeGuard` replace the duplicates. New tests: selectors after a type
  guard (passed before and after) and `static_assert`s for `AstNode`.
  Review 2026-12-22 (with nits): comments, `GuardContext`, `[[nodiscard]]`,
  plan counts and the `ProcDecl` note fixed before the commit. The
  IR of the 22 test and Project Oberon modules (64-bit and `--int32`, 44
  files) is byte-for-byte identical before and after; full ctest 174/174 in
  both trees.
- [x] 2.2 review follow-ups (2026-12-22, in pushed code): `check(TokenKind)`
  tests a token without consuming it, for `expect()` and the final `.` of
  `parseModule` (one message, built with `std::format`); the codegen test
  for `m((T))` checks the error message. Left as is: "missing digit in
  scale factor" reports the literal's start, like the hex-literal error.
- [x] `fix:` module initialisation order (found 2026-12-23 while writing a
  test for 2.3): a module was listed in `loadedUserModules_` before its
  imports, so `IMPORT A` (A imports B) ran A's body before B's; and a
  module imported directly after a transitive load (`IMPORT A, B`) was
  listed twice: initialised twice, and compiled and linked twice by the
  driver (duplicate symbols). Now a set of loaded aliases guards the
  recursion and each module is listed once, after its imports, as
  Project Oberon's `Modules.Load` initialises them. Tests (run and
  codegen) failed before and pass after. The IR of 7 Project Oberon
  modules changes only by reordering their init calls into dependency
  order; full ctest 177/177 in both trees, smoke tests included.
- [x] 2.3 `codegen.cpp`: done 2026-12-23, as two commits. f571d02: of the
  41 loops, `lookupSym` uses `views::reverse`, multi-dimensional arrays
  `views::reverse | views::drop(1)`, the three field-type loops become
  `fieldLLVMTypes()` (`views::transform` + `ranges::to`), and string
  constants use `ConstantDataArray::getString`; the transitive-import loop
  went with the init-order fix; the rest stay (IR emitted or tables filled
  per step, or already clear range-`for`s; the two `vd.exported[ni]` index
  loops read no better as `zip(iota, names)`). Then procedure types resolve
  their parameters with `paramsOf()`, like procedure declarations (one type
  object per section instead of per name; nothing compares them). Test
  first: records without a type name (no test reached `toLLVM`'s
  anonymous-struct branch). IR of 44 files byte-for-byte identical after
  each commit; clean builds, full ctest 178/178 in both trees.
- [x] `test:` pin the built-ins and SYSTEM intrinsics before 2.4 (2026-12-23):
  a coverage run (all non-smoke tests plus compiling the 22 modules) found
  ABS, SYSTEM.ADC/SBC/COND/LED never compiled, the result-type branches of
  `exprType` never reached, and no test of a wrong argument count or of an
  argument error. 12 new tests (`[builtin]` tag, plus a type guard inside a
  comparison) pin today's behaviour, all passing before any change;
  `codegen_gen.cpp` lines 89.0% → 92.6%, branches 73.7% → 79.7%; full
  ctest 190/190 in both trees. Found and left for decisions after the
  refactor (each its own `fix:` if wanted):
  - a built-in with a wrong argument count fails as "unknown procedure: X";
    `INC(i, 1, 2)`, `INCL(s, 1, 2)`, `ASSERT(TRUE, 1)`, `LEN(a, 1)` are
    accepted with the extra argument ignored;
  - SYSTEM.COND, H, REG, LDREG and LED accept any argument count;
  - `ASSERT(1)` (not BOOLEAN) is accepted;
  - `SYSTEM.VAL(A, r)` with a record r and an array type A emits invalid
    IR ("Invalid bitcast") instead of a conversion or an error.
  Checked against the canonical compiler (2026-12-23): it rejects a wrong
  count except for INC/DEC, so `INC(i, 1, 2)` is accepted there too but
  `INCL(s, 1, 2)` and `ASSERT(TRUE, 1)` are not; every standard procedure
  needs its "(".
  Not testable as is: SYSTEM.PUT's narrowing of a value wider than INTEGER
  (no expression is wider with --int32, where SYSTEM.ADR is 32 bits); and
  hosted --int32 programs cannot use SYSTEM.ADR addresses (above 4 GiB),
  so those tests run 64-bit only.
- [x] fix: the built-in `LED` takes one argument, in parentheses (found
  2026-12-23 while reviewing the built-in procedures table). oberonc
  accepted `LED`, `LED()` and `LED(1, 2)`; the canonical compiler gives
  LED one parameter and requires the "(". Those forms are now a
  wrong count like for any built-in ("unknown procedure: LED"); `LED(n)`,
  used by Oberon.Mod and Kernel.Mod, is unchanged. IR identical; ctest
  191/191 in both trees.
- [ ] 2.4 `codegen_gen.cpp` (5 commits planned 2026-12-23: loops, then dispatch
  tables for SYSTEM functions, SYSTEM procedures, built-in functions with
  their result types, built-in procedures). Loops done: of 15, `genAddr`
  takes `views::take` of its selectors (count clamped: `take` is signed and
  the default `maxSelectors` is now `numeric_limits<size_t>::max()`, not the
  C macro `SIZE_MAX`), integer `CASE` uses a range-`for`, `$...$` bytes use
  `ConstantDataArray::get`; the `exprType` name search goes with the
  built-in function table; the other 11 stay (IR per step, two indices,
  stride-2 decoding without `views::chunk`, `typeOfDesig` is the phase 3
  `std::visit` item). IR identical; ctest 190/190 in both trees.
  SYSTEM functions table done: `SysFunction{name, argCount, result, gen}`
  in a `static constexpr` array (`sysFunctions()`), looked up with
  `ranges::find`, called with `std::invoke`; the count check and its message
  in one place; `exprType` takes SYSTEM result types from the table
  (`resultType()`). Member-function pointers rather than `std::function`
  (decided with the user 2026-12-23): `std::function` is not `constexpr` and
  type erasure buys nothing for one fixed signature. IR identical; ctest
  190/190 in both trees.
  SYSTEM procedures table done: `SysProcedure{name, argCount, gen}`, with
  the count check shared (`checkSysArgCount`). Both tables now take the
  handler's arguments as `IntrinsicArgs`, a type only the dispatchers make,
  so an entry can hold only a function written as a handler, and each table
  has `static_assert(uniqueNames(table))` (a `consteval` check constrained
  by the `NamedEntry` concept, itself tested by `static_assert`s). These
  stop mistakes, not tampering: see "Trusting the generated code". IR
  identical; ctest 190/190 in both trees.
  Built-in functions table done: `BuiltinFunction{name, minArgs, maxArgs,
  result, gen}`; a count outside the range is not the built-in, and the call
  goes on as an ordinary call, as before (`LEN` takes 1 or more). `exprType`
  takes the result types from it instead of its name lists, still ignoring
  the count (with no argument, ABS and the shifts are typed like any other
  call, as before). New `ResultType` values `Char`, `Real` and
  `TypeOfFirstArg`; `TypeArg` renamed `TypePassedAsFirstArg` (the first
  argument is the type), so the two first-argument kinds differ in name,
  not only in their comments. LSL/ASR/ROR are three one-line handlers over
  `genShift(Shift, args)`, an enum instead of a second comparison of names.
  IR identical; ctest 190/190 in both trees.
- [ ] 2.5 - [ ] 2.6
- [x] `declareRuntime` helper (with 2.3): done 2026-12-23.
  `declareRuntime(name, ret, params)` declares `Oberon_NEW`, `Oberon_Trap`,
  `Out_*`, `In_*` and `HAL_*`; the comment keeps why the first two are
  always declared. IR of 44 files byte-for-byte identical (`Features.Mod`
  covers `In` and its `--int32` wrappers); full ctest 175/175 in both trees.
- [ ] intrinsic dispatch tables (with 2.4)
- [ ] phase 3 (feature list fixed after Q1)
- [ ] phase 3: `std::visit` over selectors in codegen
- [ ] evaluate `Expr`/`Stmt` as variants: proposal first
- [ ] trusting the generated code: compare oberonc built by GCC and by AppleClang
- [ ] trusting the generated code: reference IR as a CTest
