# Semantic analysis pass (proposal, 2026-12-27)

Status: proposal, reviewed with the user (2026-12-27). Every decision is
recorded under "Settled in review".

## The problem

oberonc's pipeline is lexer → parser → codegen. Oberon's context-sensitive
rules (which declaration a name refers to, the type of every expression,
the value of every constant, type compatibility) are never computed as a
whole. Codegen works them out while it generates code, and only where it
happens to need them:

| Question | Answered today by | Call sites |
|---|---|---|
| Which declaration does a name mean? | `lookupSym`, `refersToUniverse`, `modName_ + "_" + ident` lookups, `loadedAliases_`/`importedModules_`/`constModules_` checks | ~50 |
| What is an expression's type? | `exprType`, `typeOfDesig` (computed again for each question) | ~14 |
| What is a constant's value? | `foldConst`, `foldBuiltin`, `evalConstInt` (integer-only, with its own name rules) | ~20 |
| Is `x(T)` a call or a type guard? Is an argument a type? | `typeGuardOf`, `tryGetTypeArg` | ~10 |
| Is the program legal? | scattered checks, many missing; `checkArgCount`, `requireConstant` | — |

In effect it's a syntax-directed translator. Each answer is an
approximation built for one caller, and the approximations disagree. Every
check added in December 2026 exposed another one:

- A built-in was used even where the module declared a procedure of that
  name; a procedure declared further down shadowed it too early.
- Constants were typed by how they were folded: a BOOLEAN alias became the
  INTEGER -1, a SET or REAL module-level constant was dropped, and imported
  non-INTEGER constants were missing.
- `r.name` (a record field) was folded as the constant `name`, and gave
  wrong code in string comparisons and copies.
- In a module that loaded `L` only indirectly, a record variable named `L`
  had its fields folded as `L`'s constants.
- An imported string constant was copied as 8 bytes (a pointer's size).
- Local and module-level constants were accepted by different rules.
- `exprType` finds a called procedure by its global name, not through the
  scopes (open: a parameter that shadows a procedure, same-named nested
  procedures).
- Imported constants are folded in the importer's context: its `SYSTEM`
  alias, its scopes, and before the imported module's types exist (open).

Each fix pushes more code through the same approximations, which exposes
the next case: four review rounds on one fix (`9613e43`) found 15 issues of
this kind. And the language checks that are missing entirely (assignment
compatibility, parameter kinds, `ASSERT` of a BOOLEAN, `SYSTEM.VAL` not
widening, and the access rules listed under "Symbol table") all need the
very names and types that are approximated.

Codegen's errors also have no source position: `error()` throws
"codegen: msg", even though every AST node carries a `SourceLoc`.

## The goal

A pass, `OberonSemanticAnalyzer`, between the parser and codegen. It does
more than check, hence "analyzer": it resolves, types, folds and checks,
and records its results in a `SemanticModel` beside the parse tree, which
it never modifies:

1. **Resolve every name once**, through the scopes in declaration order:
   universe → module → each procedure level, plus each imported module's
   exported scope. The result is an object (constant, type, variable,
   parameter, procedure, module, built-in, or a field of a record type).
   It also settles the parser's open ambiguities: `r.x` is the variable
   `r` with a field `x` unless `r` is an imported module, and a trailing
   `v(T)` is a type guard or a call.
2. **Give every expression its type**, and every designator the object and
   type it denotes.
3. **Give every constant expression its value**, represented independently
   of the target (INTEGER, REAL, BOOLEAN, CHAR, SET, string, NIL).
4. **Check the type and access rules**, and report errors with file, line
   and column.
5. **Write the module's symbol file**, and read imported modules from
   theirs instead of re-parsing their sources.

Codegen then reads the parse tree together with the model. It decides
nothing about names, types or legality; it only maps them to LLVM. Anything it finds
inconsistent is a compiler bug: an assertion, not a user error.

Naming: the class is `OberonSemanticAnalyzer`, in its own header and
source file. `sema.hpp`, which holds only the type representation today,
is renamed to match what it holds (for example `types.hpp`).

## Why a separate pass

Checking semantics while parsing is a common design, and the canonical
Oberon compiler is a single pass: its parser looks each name up in the
symbol table as it reads it, and generates code at the same time. That
works because Oberon requires declaration before use, and it's very
compact. oberonc keeps a separate pass anyway:

- **The parser can be tested on its own.** It builds a tree with no symbol
  table, and its tests rely on that.
- **LLVM codegen needs a tree anyway.** oberonc doesn't emit code while
  parsing, so a single pass would not save a walk.
- **The migration depends on it.** Running the old and new answers side by
  side (below) only works if the new pass stands alone.
- **A second backend can share it.** The backlog's native backend for
  hosted builds (`compile-kernel-plan.md`, item 12) reads the same tree
  and model. The pass therefore stays free of LLVM.
- **The cost is small.** One more linear walk, against parsing and LLVM
  (see "Compile speed"). It should even save time: codegen recomputes
  types for each question today, the pass computes each one once.

## What stays in the parser

Only what needs no declarations:

- **Matching the closing name** (`END P` repeats `P`, for procedures and
  the module). It compares two identifiers of one production.
- **Folding `v(T)` into a type guard where the grammar alone decides it:**
  when `v(T)` is followed by `.`, `[`, `^` or `(`, it can't be a call,
  because a call's result takes no selectors in Oberon-07. The trailing
  case (`a := v(T)`) stays a call in the tree, and the pass decides it
  (codegen's `typeGuardOf` today).
- **`r.x` as a qualident,** as the grammar defines it. The pass decides
  whether `r` is a module, and records the answer in the model.
- **A node id on every node** (below): syntactic bookkeeping, like the
  source position.

## Symbol table

There isn't one to keep. Codegen's `Symbol` is a lookup cache for code
generation:

- It mixes the Oberon view with LLVM: `llvm::Value*` and a type-tag value
  sit next to the type and flags, and procedure result types and
  parameter details live in maps keyed by `llvm::Function*`
  (`procRetTypes_`, `formals_`). No object stands for a declaration.
- Imports are flattened into the global scope under mangled keys
  (`"Files_Rider"`), imported constants are also entered under their short
  names for a while (`importTempConstKeys`), and visibility of modules is
  spread over three sets (`importedModules_`, `loadedAliases_`,
  `constModules_`) and `sysAlias_`.
- Types live apart, in a flat `typeTable_` keyed by mangled strings (43
  uses); a record names its base by string; `liveTypes_` exists only to
  keep `shared_ptr` types alive for an address-keyed cache.
- Declaration order is patched in: `Symbol::reached` exists because
  procedures are entered before their declaration is reached.

So oberonc enforces none of these rules today:

- A name declared twice in one scope is an error.
- An imported variable is read-only in the importing module.
- A value parameter of array or record type is read-only.
- A FOR loop's control variable is read-only in the loop's body.
- A procedure can't reach the variables and parameters of an enclosing
  procedure; only its own, the module's, and constants at any level.

### Design

- **Objects.** One per declaration. Kind: constant, type, variable,
  parameter (value or VAR), field, procedure, module, built-in. It holds
  the name, type, exported and read-only flags, scope level, declaration
  position (for errors), the constant value for a constant, and, for a
  built-in, its `Builtin` enum value. It holds no LLVM: codegen keeps its
  own map from objects to LLVM values.
- **Scopes.** Nested: universe → module → each procedure level, searched
  from the innermost outward. Entries keep declaration order (parameters,
  fields and exports depend on it). A name is entered when its
  declaration is reached, procedures at their heading, so `reached`
  disappears; entering a name twice in a scope is the duplicate error.
- **Built-ins and SYSTEM.** Built-ins are objects in the universe scope,
  so a module's own declaration shadows one naturally (no
  `refersToUniverse`). `SYSTEM` is a pseudo-module object with its own
  scope; `HAL`, `Out` and `In` are modules too.
- **Modules.** Each imported module is a module object whose scope holds
  its exports, built once, from its symbol file. An alias is another name
  for the same object. A module that is loaded only because another one
  imports it is shared, but not visible to the importer. No mangled keys,
  no temporary short names.
- **Types.** Named types are type objects. A record points to its base
  type, a pointer to its base type, and pointers declared before their
  record are resolved at the end of the declaration sequence. Oberon
  mostly compares types by name, so a type is one object, shared, and
  "the same type" is the same object, including across modules.
- **Ownership.** The table owns objects and types, at stable addresses
  (for example a `std::deque`, or vectors of `unique_ptr`); the semantic
  model points to them without owning them. This replaces the
  `shared_ptr` types and `liveTypes_`.
- **Plain data.** A module's exported scope holds nothing but names,
  kinds, types, values, flags and link names: no AST pointers, no LLVM.
  That is what lets it be written to a symbol file and read back.

## Symbol files

Decided in review (2026-12-27): oberonc reads and writes symbol files in
this pass, following the canonical compiler's approach, both for the
comparison and because it is what makes imports cheap.

### How they work

- **Compiling a module writes its symbol file** (`M.smb`), and importing
  a module reads only that file: never its source, nor its imports'
  sources. An import whose symbol file doesn't exist is an error, so
  modules are compiled imports first.
- **Contents:** the module's name, a format version and the key (below),
  then each exported object in declaration order: its kind, name and
  type, and what its kind needs: a constant's value; a variable's or
  procedure's link name; for a record type, the pointer types declared
  to it before it existed.
- **Types are written once, then referenced** by a number assigned the
  first time a named type is written.
- **Layout comes along:** field offsets, record size, extension level and
  the type descriptor's link name. An unexported field is not written by
  name, but the offsets of pointers inside it are, since the garbage
  collector needs them.
- **Types from other modules are written by reference:** a type a module
  uses from another (a record extending `Texts.Text`, say) is written as
  that module's name, key and type name. Reading it finds the type in
  that module's object, or enters it there, so it is the same object
  however it was reached, without reading that module's file.
- **A key fingerprints the interface.** When a module is recompiled and its
  exports haven't changed, the key stays the same and the old file is
  kept, so its importers needn't be recompiled. When they have changed,
  the compiler writes the new file only when allowed to (an option);
  otherwise it's an error, so an interface never changes by accident.
- **The object file records keys:** the module's own key, and the name
  and key of each module it imports. The compiler doesn't compare them;
  the loader does, and refuses to load a module whose import's key
  differs from the loaded module's ("key conflict").
- **No output after an error:** with any error, neither the symbol file
  nor the object file is written.

### For oberonc

- **The key is a strong hash** of the interface, in the role of the
  canonical checksum (a sum of the file's words, which some changes can
  cancel out).
- **Build order is imports first, as in the canonical compiler.** Each
  module is compiled on its own, and an import whose symbol file doesn't
  exist is the error "import not available". The `oberonc` driver stops
  compiling the imported modules it finds next to the source; whoever
  builds a program (a script, the kernel's CMake rules, the tests)
  compiles its modules in dependency order.
- **Keys in object files, checked at link time.** Each object records its
  own key and its imports' names and keys, as in the canonical system,
  where the loader compares them. We link statically, so there is no
  loader: instead each object defines a symbol named with its module's
  key (`Texts__key_<hex>`) and references the key symbol of each import
  it was compiled against. An importer built against an old interface
  then fails to link, with an undefined symbol naming the module, at no
  run-time cost.
- **Why it matters:** the linker matches names only, and an importer has
  its imports' layouts compiled in: record sizes, field offsets, the
  offsets of its own extensions' fields, parameter passing, constant
  values. Records the caller owns and the library fills in through VAR
  parameters (`Texts.Reader`, `Texts.Scanner`, often locals) are the
  usual way modules are used, so an importer that wasn't recompiled
  overwrites its stack or heap. Adding a field at the end of a record is
  enough.
- **Our own format, the same structure.** It can't be byte-compatible with
  the RISC5 files: our sizes and layout differ (64-bit, or `--int32`), and
  we have `HAL`, `Out` and `In`.
- **The file names its target configuration** (`--int32` or not, and the
  data layout), because offsets and sizes depend on it. Importing a file
  of another configuration is an error, not wrong code.
- **Two components, one per direction, both through the symbol table:**
  - `ModuleImporter` reads imports: it finds `M.smb` for an imported name
    (in the source's directory or along a search path; "import not
    available" if missing), checks the format version and the target
    configuration, and builds the module's objects and types in the
    symbol table. It reads each module once per compile, so a module or
    a re-exported type reached through two import paths is one object,
    and it keeps each import's key for the object file and the key
    symbols.
  - `SymbolFileWriter` walks the module's exported scope and writes the
    file, computing the key and keeping the old file when the key is
    unchanged.

  The analyzer uses both, but each is tested on its own (the round trips
  below). They are not called loaders, to keep them apart from the
  run-time loader below.
- **Module initialization: each module initializes its own imports.**
  Today `oberon_main` calls the `_init` of every module in the main
  module's import closure, which it knows only because the re-parse walks
  every import's imports. A symbol file lists only the modules whose types
  it re-exports, so with the re-parse gone that closure is gone too.
  Instead, as the canonical loader does when it loads a module (its
  imports first, depth-first, each once, then the module body):
  - `M_init()` first calls the `_init` of each of its imports, in import
    order, then runs its own body;
  - a per-module "initialized" flag makes a second call return at once;
  - `oberon_main()` calls only the main module's init.

  No module needs more than its direct imports, which it knows. The cost
  is one flag test per module at startup. The call to an import's init is
  also where the importer references that import's key symbol. Tests: the
  initialization order of a diamond of imports (each body once, imports
  first), and the same order as today's for the Project Oberon modules.
- **The run-time loader is a later item, in the kernel.** Project Oberon
  loads modules at run time (`Modules.Load` in `project-oberon/Modules.Mod`:
  imports first, key comparison, linking, then the body); commands such as
  `Edit.Open` go through it. Our kernel compiles `Modules.Mod` but
  disables `Load`, since everything is statically linked:
  `compile-kernel-plan.md` item 3 (a static table of modules and
  commands) and its "Module loading" question cover it. In hosted builds
  the counterpart would be `dlopen`. Whatever object format such a loader
  reads records each module's imports and keys as described here, so it
  slots in without changing the compiler's design.
- **It replaces the re-parse.** `loadModuleInterface` (which re-parses each
  imported source and its imports, on every compile) is deleted, and with
  it fix A's importer-context limits: an imported module's objects arrive
  already analysed, in its own context.
- **Tests:** write-then-read round trips; the key unchanged when only a
  procedure body changes and changed when an export changes; a type from
  another module that is one object through two import paths; a
  configuration mismatch; a missing symbol file; an interface change
  without the option.

## Compile speed

Measured 2026-12-27 on the 16 Project Oberon modules (4,668 lines,
`--int32`, a Debug build of oberonc, best of 3):

| | Total |
|---|---|
| oberonc (lex, parse, codegen to LLVM IR, verify) | 405 ms |
| `llc -O2` (IR to object file) | 959 ms |

- **Re-parsing imports already shows:** `Edit` (232 lines, eight imports)
  takes 40 ms, `Viewers` (206 lines, one import) 17 ms. For a large
  program this grows with modules × import depth. Symbol files remove it.
- **A fixed floor of about 13 ms** per run (start-up and LLVM set-up).
- **The LLVM backend is the larger cost**, 2.4 times the front end. Symbol
  files keep the front end fast as programs grow; matching the canonical
  compiler's or Go's speed overall also needs a fast backend: a `-O0`
  development mode first, and later the native backend for hosted builds
  (backlog item 12). The pass must not rule that out (it doesn't: it is
  free of LLVM).

Go's compiler, for comparison, is multi-pass (parsing, then type checking
of the whole package as its own pass, then IR passes and an SSA backend).
Its speed comes from reading compiled export data instead of sources,
from the language keeping imports simple, from parallel and cached builds,
and from its own backend: the number of passes is not what matters.

Follow-ups, outside this pass: a compile-time benchmark that CI tracks
(Release build); compiling independent modules in parallel (imports can't
form cycles); the `-O0` mode.

## Design details

### Where the results live: a semantic model, by node id

Decided in review (2026-12-27). The parse tree is immutable once parsed.
The analyzer's results go into a separate `SemanticModel`, indexed by
node ids, not into fields on the nodes and not into a new tree.

**Node ids.** The parser gives every node it creates (expressions,
designators, statements, declarations, type expressions) a dense id, a
`uint32_t` counter, stored in the node like its `SourceLoc`. It is the
only addition to the AST. The parser then hands the tree out as `const`,
and the analyzer and codegen take it by `const&`, so immutability is
enforced by the compiler rather than by convention.

**The model.** Built by the analyzer, read-only afterwards. It holds
plain vectors indexed by node id (no hashing; compact and contiguous),
and typed accessors that assert the entry was filled: reading a node the
analyzer skipped is a compiler bug reported at once, at its source.

| Node | What the model records |
|---|---|
| every expression | its type; its value, if constant |
| designator | the object its name resolves to; whether a qualident `r.x` is variable `r` with field `x` (or module `r`'s object `x`); for each selector, the resulting type, and the field object or guarded type |
| call (expression or statement with arguments) | a variant: procedure call (callee and signature), built-in (its `Builtin` value), or type guard |
| type expression | the type it denotes |
| `CONST`/`TYPE`/`VAR` (per name)/procedure declaration | the object it declares |
| FOR statement | the control variable's object |
| CASE statement | integer or type case, and the label values |
| module | its module object and its imported module objects |

What was written stays in the tree; what it means is in the model. Codegen
takes both: `(const Module&, const SemanticModel&)`. Interpreting a
qualident as a field, or a call as a type guard, is codegen reading the
model's answer, not a rewritten tree.

**Why not the alternatives:**

- **Fields on the nodes** (`Expr::type` and so on): the smallest change,
  but it mixes the meaning into the parser's structures, a node can't tell
  whether it has been analysed, and the two ambiguities would be settled
  by mutating the tree.
- **Hash maps keyed by node address:** the same separation, but a lookup
  for every read; node ids give the separation at the cost of an indexed
  load.
- **A second, typed tree** built by the analyzer (`FieldAccess`,
  `BuiltinCall`, `TypeGuard`, ...): the cleanest consumer interface, no
  ambiguous forms left for codegen, but about 30 new node types and a
  codegen switch in one large step instead of small checked ones. To be
  revisited once the analyzer has matured and is codegen's only source of
  truth; translating tree plus model into a typed tree is then
  mechanical.

**Memory** (measured 2026-12-27, `--int32`, heap in use): a parse tree
costs 350–550 bytes per source line, 455 KiB for the largest Project
Oberon module (TextFrames, 856 lines); codegen's own heap is about three
times that (1,368 KiB for TextFrames, without LLVM's set-up). The model
adds roughly half a tree's worth; a typed tree would add at most one more
tree, raising the front end's peak by about a quarter, not doubling it.
None of the options is decided by memory.

### Constant values

Constant values are held in a small `ConstValue` variant (`int64_t`,
`double`, `bool`, `char`, a set as `uint64_t`, `std::string`, nil), not
`llvm::Constant`. Folding rules (wrap-around, floor `DIV`/`MOD`, ordered
`#` on REAL, a shift count modulo the word size) need the INTEGER and SET
width, which comes from `--int32`.

`SYSTEM.SIZE(T)` needs type sizes, which today come from LLVM's
`DataLayout`. Decided: the pass gets a small target description (the size
and alignment of each basic type, and the record layout rule), so `SIZE`
is an ordinary constant usable in array lengths. Symbol files need the
same description for their offsets and sizes.

Whether the description is right in every case is checked continuously,
not once:

- codegen asserts, for every type it lays out, that the description's
  size, alignment and field offsets equal LLVM's `DataLayout`;
- a test lays out every type of the test suite and of the Project Oberon
  modules, in both configurations (64-bit and `--int32`);
- CI runs both on x86_64 Linux and arm64 macOS.

A case the description gets wrong fails loudly instead of giving a wrong
`SIZE` or offset.

### Built-ins

One table in the pass describes each built-in: name, scope (universe or
`SYSTEM`), argument count, the kinds each argument may have
(variable/constant/type, and type), and its result type rule. It checks the
call and records its `Builtin` enum value in the model. Codegen's four tables
then dispatch on that enum (an exhaustive `switch`, or a table indexed by
it) instead of looking up names. Codegen keeps only the code-generating
handlers. Name and count checks happen once, in one place, and a handler
can't be reached for a name the pass didn't resolve to it.

### Errors

An error carries a `SourceLoc` and a message, and `main.cpp` prints it as
`file:line:col: message`, as parse errors are. The pass collects several
errors from the start, as the canonical compiler does:

- after an error, the offending expression gets an error type that every
  check accepts silently, so one mistake doesn't cascade into more;
- an error at almost the same position as the previous one is not
  reported, and reporting stops after 25 errors;
- with any error, no symbol file or object file is written.

The parser still stops at its first error. Resynchronising after a syntax
error (skipping to the next token that can start a statement or
declaration) is parser work, a separate later item.

## What codegen loses

`exprType`, `typeOfDesig`, `foldConst`, `foldBuiltin`, `evalConstInt`,
`refersToUniverse`, `tryGetTypeArg`, `typeGuardOf`, the name rules in
`lookupSym`, `checkArgCount`, `requireConstant`, `constModules_`,
`loadModuleInterface`, and every "is this legal?" check. That's roughly a
third of `codegen.cpp` and `codegen_gen.cpp` (3,600 lines today). The pass
itself, with symbol files, is likely 2,000–3,000 lines. The net size
changes little, but each rule then lives in one place.

Codegen keeps what is its own: mapping types to LLVM and laying them out,
the calling convention (by-reference parameters, hidden length and
type-tag arguments), runtime calls, and the code-generating handlers.

## Migrating without a rewrite

Each step is its own commit (or a few). After each one, the full ctest
passes in both trees and the IR of the 44 reference files is unchanged,
except where a step deliberately fixes a bug, with a failing test first.

0. **Expr and Stmt as variants** (the separate phase 3 item). This is not
   strictly needed, but the pass is a new walk over every node kind, and
   with variants a missed kind fails to compile, in the pass and in
   codegen. Otherwise the pass adds ~80 more `dynamic_cast`s that would be
   converted later. Recommendation: do it first, as its own proposal and
   decision.
1. **Node ids, symbol table and names.** The parser numbers its nodes and
   returns a `const` tree. The pass builds the objects and scopes
   (imported modules still analysed from source in this step) and records
   every designator's object in the model, including the qualident/field
   and call/type-guard interpretations. During this step codegen still resolves
   names itself, and asserts that its answer agrees with the pass's
   (shadow mode) over the test suite and the 14 Project Oberon modules.
   Once they agree, codegen reads the model, and its name logic and
   `refersToUniverse` are deleted. The duplicate-declaration and access
   rules (read-only, levels) land here, one commit each, failing test
   first, as does declaration before use: a body may not call one of the
   module's own procedures declared after it.
2. **Types.** Type construction moves to the pass, and the model records
   every expression's type. In shadow mode, `exprType`/`typeOfDesig` are
   asserted equal to the model's answer, then deleted.
3. **Constants.** The pass folds constants into `ConstValue`, and codegen
   turns them into `llvm::Constant`. `foldConst`, `foldBuiltin` and
   `evalConstInt` are deleted.
4. **Symbol files.** Writing first, then reading. While both paths exist,
   a test asserts that a module read from its symbol file gives the same
   objects as the module analysed from source. Then
   `loadModuleInterface` and the re-parse are deleted, and the build
   works in imports-first order with the `.smb` files: the driver no
   longer compiles imported modules, and the kernel's CMake rules and the
   tests compile modules in dependency order. Objects record their own and
   their imports' keys and reference their imports' key symbols, with a
   test that an importer not recompiled after an interface change fails
   to link. Reading and writing are the `ModuleImporter` and
   `SymbolFileWriter` components. Module initialization moves to each
   module's init calling its imports' inits, guarded by a run-once flag,
   before the re-parse (which today supplies `oberon_main`'s list of
   inits) is deleted.
5. **Checks.** The type rules, one commit per group (assignment,
   comparison, parameter passing, built-in arguments, statements), each
   with tests. The open fixes land here: `exprType`'s procedure lookup,
   `ASSERT` of a BOOLEAN (its test is on the local branch
   `wip/assert-boolean`), and `SYSTEM.VAL` not widening; also `NEW` of a
   pointer to a record only, and `LEN` of an array only.
6. **Errors with positions** throughout, and codegen's remaining
   user-facing errors become assertions.

Shadow mode is what makes the migration trustworthy: old and new answers
run side by side on real code before the old one is removed, in the spirit
of the "Trusting the generated code" items.

## Ordering against the C++23 plan

The remaining built-in fixes split by where they belong:

- **Codegen-side, worth doing now:** fix 5 (`ADC`, `SBC`, `UML`, `LED` as
  predeclared built-ins) and fix 6 (`UML`'s result), plus the last 2.4
  commit (the built-in procedures table). Their handlers survive the pass
  unchanged; only the dispatch key changes later.
- **Type checks, better done in the pass:** fix B (`exprType`'s procedure
  lookup), fix 3 (`ASSERT` of a BOOLEAN) and fix 4 (`SYSTEM.VAL`). Done
  in codegen now, they'd add more approximations to delete later. Their
  tests (the stashed `ASSERT` test, the shadowing cases) become the pass's
  acceptance tests.

Suggested order: fixes 5 and 6 → the 2.4 procedures table → 2.5/2.6 → the
variants decision (step 0) → steps 1–6 → phase 3. Phase 3's
`std::expected` item should follow the pass's error design rather than
come before it.

## Settled in review (2026-12-27)

- The pass sits between the parser and codegen, separate from both, and
  is named `OberonSemanticAnalyzer`.
- It owns everything that needs declarations, scopes, types or values;
  the parser keeps only the three items under "What stays in the parser".
- A symbol table is designed as part of it, as above.
- Symbol files, in the canonical compiler's way, are part of this pass,
  not a later addition.
- A native backend for hosted builds goes to the backlog
  (`compile-kernel-plan.md`, item 12); the pass stays free of LLVM so it
  can serve both backends.
- The results live in a `SemanticModel` indexed by node ids; the parse
  tree is immutable after parsing. A typed second tree is to be revisited
  once the analyzer has matured.
- Expr and Stmt become variants first (step 0, its own proposal), so a
  node kind the pass or codegen misses is a compile error.
- A target description in the pass makes `SYSTEM.SIZE` an ordinary
  constant, verified against LLVM as described under "Constant values".
- The ordering above: fixes 5 and 6 and the procedures table first;
  fixes B, 3 and 4 move into the pass.
- The pass collects several errors (see "Errors"); parser recovery is a
  separate later item.
- The symbol-file key is a strong hash.
- Build order is imports first, as in the canonical compiler; the driver
  no longer compiles imported modules.
- Keys are recorded in object files as in the canonical system, and
  checked at link time through key symbols, since static linking has no
  loader to check them.
- Symbol files are read by a `ModuleImporter` and written by a
  `SymbolFileWriter`, separate components used by the analyzer.
- Each module's init calls its imports' inits, once each, imports first,
  replacing the init list the re-parse provides today (step 4).
- A run-time module loader is kernel work (`compile-kernel-plan.md`
  item 3); the object format records imports and keys so it can be added
  without changing the compiler's design.
