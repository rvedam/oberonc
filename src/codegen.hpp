#pragma once
#include "ast.hpp"
#include "sema.hpp"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Value.h>
#include <llvm/IR/Function.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <limits>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>

// -----------------------------------------------------------------------
// Oberon-07 → LLVM IR code generator
//
// Usage:
//   CodeGen cg("Hello");
//   cg.generate(parsedModule);
//   cg.writeIR("Hello.ll");
//
// The module body (BEGIN … END Mod.) becomes void oberon_main().
// Each procedure P in module M becomes @M_P.
// Module-level variables become LLVM globals.
// -----------------------------------------------------------------------

class CodeGen {
  public:
    explicit CodeGen(const std::string& moduleName);

    void generate(const Module& mod);
    void writeIR(const std::string& path);
    void writeIR(llvm::raw_ostream& os);
    void writeObject(const std::string& path); // emit native object file
    void setModulePaths(std::span<const std::string> paths) {
        modulePaths_.assign(paths.begin(), paths.end());
    }
    void setModuleInitOnly(bool v) {
        moduleInitOnly_ = v;
    }
    // Project Oberon ABI: INTEGER and SET are 32-bit (storage and arithmetic),
    // integer literals wrap to 32 bits, LSL/ASR/ROR use RISC5 semantics.
    void setInt32(bool v) {
        int32_ = v;
    }

    // User modules that were loaded, as (alias, modName), once per module and
    // in dependency order: the order to initialise and link them in.
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>&
    loadedUserModules() const {
        return loadedUserModules_;
    }

  private:
    // ---- LLVM context ----
    llvm::LLVMContext ctx_;
    std::unique_ptr<llvm::Module> llvmMod_;
    std::unique_ptr<llvm::IRBuilder<>> b_;
    std::string modName_;
    // Host target. Created up front so llvmMod_ has the real data layout
    // while code is generated: SIZE, NEW and record copies take type sizes
    // from it, and must agree with the layout the object is emitted with.
    std::unique_ptr<llvm::TargetMachine> tm_;

    // ---- Semantic state ----
    std::set<std::string> importedModules_;
    // The modules whose constants a qualified name in a constant expression
    // can name: this module's imports, or an imported module's own imports
    // while its constants are folded.
    const std::set<std::string>* constModules_ = &importedModules_;
    std::unordered_map<std::string, OberonTypePtr> typeTable_;
    std::unordered_map<OberonType*, llvm::Type*> llvmTypeCache_;
    // Keeps every OberonType we've cached alive so llvmTypeCache_ keys stay valid.
    // Without this, short-lived types (proc-local vars, params) can be freed and
    // their address reused, causing stale cache hits with the wrong LLVM type.
    std::vector<OberonTypePtr> liveTypes_;

    // ---- Module search paths (for resolving imports) ----
    std::vector<std::string> modulePaths_;
    // (alias, modName) of each imported user module, once per module, in
    // dependency order: a module comes after the modules it imports.
    std::vector<std::pair<std::string, std::string>> loadedUserModules_;
    // Aliases whose interface is loaded or being loaded. A module imported
    // under two names is loaded once per name, but listed once above.
    std::set<std::string> loadedAliases_;
    bool moduleInitOnly_ = false; // generate ModName_init instead of oberon_main
    bool int32_ = false;          // 32-bit INTEGER/SET (see setInt32)
    std::string sysAlias_;        // alias used to import SYSTEM (usually "SYSTEM")

    // ---- Symbol table ----
    struct Symbol {
        OberonTypePtr type;
        llvm::Value* llvmVal = nullptr;
        bool isConst = false;
        bool isVar = false;            // VAR param – llvmVal is already a ptr
        llvm::Value* tagVal = nullptr; // VAR record param: hidden dynamic type tag
        // False for a procedure until its heading is generated: declareProcs
        // enters a level's procedures before any body, but a declaration's
        // scope starts at the declaration (see refersToUniverse).
        bool reached = true;
    };
    using Scope = std::unordered_map<std::string, Symbol>;
    std::vector<Scope> scopes_;

    // ---- String literal dedup ----
    std::unordered_map<std::string, llvm::GlobalVariable*> strLiterals_;

    // ---- External / imported functions ----
    std::unordered_map<std::string, llvm::Function*> extFuncs_;

    // ---- Formal parameter tracking ----
    // Per Oberon formal (not per LLVM parameter): whether the actual is passed
    // by address, and which hidden argument (if any) follows it.
    enum class Hidden : uint8_t { None, Len, Tag };
    struct Formal {
        OberonTypePtr type;
        bool byRef = false;           // VAR, array or record: pass address
        Hidden hidden = Hidden::None; // Len: open-array i64 length; Tag: VAR record type tag
    };
    std::unordered_map<llvm::Function*, std::vector<Formal>> formals_;
    std::unordered_map<llvm::Function*, OberonTypePtr> procRetTypes_;

    // ---- Per-function state ----
    llvm::Function* curFunc_ = nullptr;
    llvm::BasicBlock* exitBlock_ = nullptr; // unified function exit
    llvm::AllocaInst* retAlloca_ = nullptr; // holds return value

    // ----------------------------------------------------------------
    // Type handling
    // ----------------------------------------------------------------
    void registerBuiltins();
    OberonTypePtr resolveTypeName(const std::string& mod, const std::string& name);
    OberonTypePtr resolveType(const TypeExpr& te);
    llvm::Type* toLLVM(OberonTypePtr t);
    std::vector<llvm::Type*> fieldLLVMTypes(const OberonType& record);
    llvm::IntegerType* intTy();             // LLVM type of INTEGER/SET values (i32 or i64)
    llvm::ConstantInt* intConst(int64_t v); // INTEGER constant, wrapped to intTy()
    llvm::Type* realTy();                   // LLVM type of REAL (double, or float with --int32)
    llvm::PointerType* ptrTy();             // the (opaque) pointer type, ptr
    std::vector<Formal> makeFormals(const std::vector<ProcParam>& params);
    // Appends LLVM parameter types (including hidden ones) for the formals.
    void formalLLVMTypes(const std::vector<Formal>& fs, std::vector<llvm::Type*>& out);
    std::vector<ProcParam> paramsOf(const FormalParameters* fp);
    llvm::FunctionType* toLLVMFunctionType(OberonTypePtr t); // unwrapped fn type for indirect calls

    // Two-pass type declaration processing
    void registerTypeDecls(const std::vector<TypeDecl>& decls); // pass 1: stubs
    void fillTypeDecls(const std::vector<TypeDecl>& decls);     // pass 2: bodies

    // ----------------------------------------------------------------
    // Declaration generation
    // ----------------------------------------------------------------
    void genImports(const std::vector<ImportEntry>& imports);
    void declareRuntime(const std::string& name, llvm::Type* ret,
                        llvm::ArrayRef<llvm::Type*> params);
    void loadModuleInterface(const std::string& alias, const std::string& modName);
    void genConstDecls(const std::vector<ConstDecl>& decls);
    void genVarDecls(const std::vector<VarDecl>& decls, bool global);
    void declareProcs(const std::vector<std::shared_ptr<ProcDecl>>& procs);
    void genProc(const ProcDecl& pd);
    void genDecls(const DeclarationSequence& ds, bool global);

    // ----------------------------------------------------------------
    // Statement generation (codegen_gen.cpp)
    // ----------------------------------------------------------------
    void genStmts(const StmtSeq& stmts);
    void genStmt(const Stmt& s);
    void genAssign(const AssignStmt& s);
    void genCall(const ProcCallStmt& s);
    void genSysCall(const ProcCallStmt& s); // SYSTEM proper-procedure intrinsics
    void genIf(const IfStmt& s);
    void genCase(const CaseStmt& s);
    void genWhile(const WhileStmt& s);
    void genRepeat(const RepeatStmt& s);
    void genFor(const ForStmt& s);

    // ----------------------------------------------------------------
    // Expression generation (codegen_gen.cpp)
    // ----------------------------------------------------------------
    struct AddrResult {
        llvm::Value* addr;
        OberonTypePtr type;
    };

    llvm::Value* genExpr(const Expr& e);
    AddrResult genAddr(const Designator& d,
                       std::size_t maxSelectors = std::numeric_limits<std::size_t>::max());
    std::vector<llvm::Value*> genArgs(const std::vector<ExprPtr>* actuals, llvm::FunctionType* fty,
                                      const std::vector<Formal>* formals);
    void genArrayOrRecordCopy(llvm::Value* dst, OberonTypePtr dstTy, const Expr& src,
                              llvm::Value* dstLen = nullptr);
    llvm::Value* genStringOperand(const Expr& e);
    llvm::Value* genLength(const Expr& arrayArg, OberonTypePtr argTy); // i64 element count
    llvm::Value* genCallVal(const DesignatorExpr& de);                 // call as expression
    llvm::Value* genSysCallVal(const DesignatorExpr& de);              // SYSTEM function intrinsics

    // ---- Intrinsic dispatch tables (codegen_gen.cpp) ----
    using Args = std::vector<ExprPtr>;
    // The arguments of an intrinsic call, as its handler receives them. A
    // type of its own, made only by the dispatchers, so that a table entry
    // can hold only a member function written as an intrinsic handler, not
    // any helper that happens to take an argument vector.
    class IntrinsicArgs {
      public:
        explicit IntrinsicArgs(const Args& args)
            : args_(args) {}
        const ExprPtr& operator[](std::size_t i) const {
            return args_[i];
        }
        std::size_t size() const {
            return args_.size();
        }

      private:
        const Args& args_;
    };
    // Result type of an intrinsic function, as exprType reports it.
    enum class ResultType {
        Integer,
        Boolean,
        Char,
        Real,
        TypePassedAsFirstArg, // the type named by the first argument (SYSTEM.VAL)
        TypeOfFirstArg,       // the type of the first argument (ABS, LSL, ASR, ROR)
    };
    // A SYSTEM function: its name, the argument count it requires (an error
    // otherwise), its result type and the member function that generates it.
    struct SysFunction {
        std::string_view name;
        std::size_t argCount;
        ResultType result;
        llvm::Value* (CodeGen::*gen)(IntrinsicArgs args);
    };
    // A SYSTEM procedure: the same without a result.
    struct SysProcedure {
        std::string_view name;
        std::size_t argCount;
        void (CodeGen::*gen)(IntrinsicArgs args);
    };
    // A built-in function procedure: its name, the argument counts it takes
    // (any other count is an error), its result type and the member function
    // that generates it.
    struct BuiltinFunction {
        std::string_view name;
        std::size_t minArgs;
        std::size_t maxArgs;
        ResultType result;
        llvm::Value* (CodeGen::*gen)(IntrinsicArgs args);
    };
    static std::span<const SysFunction> sysFunctions();
    static const SysFunction* findSysFunction(std::string_view name);
    static std::span<const SysProcedure> sysProcedures();
    static std::span<const BuiltinFunction> builtinFunctions();
    static const BuiltinFunction* findBuiltinFunction(std::string_view name);
    // No upper limit on the argument count (INC, DEC).
    static constexpr std::size_t anyCount = std::numeric_limits<std::size_t>::max();
    // Reports a call of the intrinsic name with a count outside min..max
    // (exact: min == max; no upper limit: max == anyCount).
    void checkArgCount(std::string_view name, std::size_t min, std::size_t max, std::size_t given);
    // Reports an argument of the intrinsic name that is not a constant.
    void requireConstant(std::string_view name, const Expr& arg);
    OberonTypePtr resultType(ResultType result, const Args& args);
    llvm::Value* sysAdr(IntrinsicArgs args);
    llvm::Value* sysSize(IntrinsicArgs args);
    llvm::Value* sysBit(IntrinsicArgs args);
    llvm::Value* sysVal(IntrinsicArgs args);
    llvm::Value* sysAdc(IntrinsicArgs args);
    llvm::Value* sysSbc(IntrinsicArgs args);
    llvm::Value* sysUml(IntrinsicArgs args);
    llvm::Value* sysCond(IntrinsicArgs args);
    llvm::Value* sysH(IntrinsicArgs args);
    llvm::Value* sysReg(IntrinsicArgs args);
    llvm::Value* builtinAbs(IntrinsicArgs args);
    llvm::Value* builtinOdd(IntrinsicArgs args);
    llvm::Value* builtinLen(IntrinsicArgs args);
    llvm::Value* builtinOrd(IntrinsicArgs args);
    llvm::Value* builtinChr(IntrinsicArgs args);
    llvm::Value* builtinFloor(IntrinsicArgs args);
    llvm::Value* builtinFlt(IntrinsicArgs args);
    llvm::Value* builtinLsl(IntrinsicArgs args);
    llvm::Value* builtinAsr(IntrinsicArgs args);
    llvm::Value* builtinRor(IntrinsicArgs args);
    enum class Shift { Left, ArithmeticRight, Rotate };
    llvm::Value* genShift(Shift shift, IntrinsicArgs args); // LSL, ASR, ROR
    void sysGet(IntrinsicArgs args);
    void sysPut(IntrinsicArgs args);
    void sysCopy(IntrinsicArgs args);
    void sysLed(IntrinsicArgs args);
    void sysLdreg(IntrinsicArgs args);

    // Returns the resolved OberonType if expr is a bare type-name designator
    // (used by SYSTEM.SIZE and SYSTEM.VAL), otherwise nullptr.
    OberonTypePtr tryGetTypeArg(const Expr& e);
    // If de has the call form v(T) with T a record or pointer type, it is a
    // type guard (the parser cannot tell it from a call); returns T.
    OberonTypePtr typeGuardOf(const DesignatorExpr& de);

    // ----------------------------------------------------------------
    // Helpers
    // ----------------------------------------------------------------
    llvm::GlobalVariable* getOrCreateStrLit(const std::string& content);
    llvm::Value* strLitPtr(llvm::GlobalVariable* gv); // address of the string's first byte
    int64_t parseIntLit(const std::string& raw);
    double parseRealLit(const std::string& raw);
    std::string parseStrContent(const std::string& raw); // strip delimiters
    int64_t evalConstInt(const Expr& e);                 // evaluate compile-time integer
    // A constant expression's value, folded according to its type.
    struct ConstValue {
        OberonTypePtr type;
        llvm::Constant* value;
    };
    // The value of e if it is a constant expression this compiler folds
    // (literals, named constants, operators and set constructors over them),
    // otherwise nullopt.
    std::optional<ConstValue> foldConst(const Expr& e);
    std::optional<ConstValue> foldBuiltin(const DesignatorExpr& de); // built-in of constants

    OberonTypePtr typeOfDesig(const Designator& d);
    OberonTypePtr exprType(const Expr& e); // best-effort static type, nullptr if unknown
    bool isSetExpr(const Expr& e);
    static bool isCharArray(const OberonTypePtr& t);

    // ---- Run-time type information (record type descriptors) ----
    // A descriptor is a global { ptr base } named "<Module>_<Type>__td".
    // Heap records carry their descriptor in an 8-byte header before the
    // object; VAR record parameters receive it as a hidden argument.
    llvm::StructType* tdStructTy();
    llvm::Value* tdRef(const OberonTypePtr& recTy); // ptr, null if no descriptor
    void emitTypeDescriptor(const OberonTypePtr& recTy);
    llvm::Value* genRecordTag(const Designator& d, const OberonTypePtr& staticTy);
    llvm::Value* genIsTest(const Designator& d, const OberonTypePtr& target);
    llvm::Function* getRuntimeHelper(const std::string& name); // module-private helpers

    void pushScope() {
        scopes_.emplace_back();
    }
    void popScope() {
        scopes_.pop_back();
    }
    void addSym(const std::string& n, Symbol s) {
        scopes_.back()[n] = std::move(s);
    }
    Symbol* lookupSym(const std::string& n);
    // True if d is unqualified and no declaration reached so far in an
    // enclosing scope has its name, so that it can only name a predeclared
    // identifier such as a built-in. A module's own procedure named NEW or
    // LEN shadows the built-in from its heading on; a body above it still
    // gets the built-in.
    bool refersToUniverse(const Designator& d);

    llvm::AllocaInst* createEntryAlloca(llvm::Function* fn, llvm::Type* t, const std::string& name);
    llvm::Value* coerce(llvm::Value* v, llvm::Type* targetTy);
    bool blockTerminated();

    [[noreturn]] void error(const std::string& msg) {
        throw std::runtime_error("codegen: " + msg);
    }
};
