#include "codegen.hpp"
#include "lexer.hpp"
#include "parser.hpp"

#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/IR/DataLayout.h>

#include <algorithm>
#include <cmath>
#include <cassert>
#include <fstream>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <cstdlib>
#include <cstring>

// -----------------------------------------------------------------------
// Constructor / writeIR
// -----------------------------------------------------------------------
CodeGen::CodeGen(const std::string& moduleName)
    : llvmMod_(std::make_unique<llvm::Module>(moduleName, ctx_))
    , b_(std::make_unique<llvm::IRBuilder<>>(ctx_))
    , modName_(moduleName) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    std::string targetTriple = llvm::sys::getDefaultTargetTriple();
    std::string err;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(targetTriple, err);
    if (!target)
        throw std::runtime_error("LLVM target lookup failed: " + err);

    llvm::TargetOptions opt;
    auto rm = std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_);
    tm_.reset(target->createTargetMachine(targetTriple, "generic", "", opt, rm));
    llvmMod_->setTargetTriple(targetTriple);
    llvmMod_->setDataLayout(tm_->createDataLayout());
}

void CodeGen::writeIR(const std::string& path) {
    std::error_code ec;
    llvm::raw_fd_ostream os(path, ec, llvm::sys::fs::OF_None);
    if (ec)
        throw std::runtime_error("cannot open output: " + ec.message());
    writeIR(os);
}

void CodeGen::writeIR(llvm::raw_ostream& os) {
    std::string err;
    llvm::raw_string_ostream es(err);
    if (llvm::verifyModule(*llvmMod_, &es)) {
        es.flush();
        throw std::runtime_error("LLVM module verification failed:\n" + err);
    }
    llvmMod_->print(os, nullptr);
}

void CodeGen::writeObject(const std::string& path) {
    {
        std::string err;
        llvm::raw_string_ostream es(err);
        if (llvm::verifyModule(*llvmMod_, &es)) {
            es.flush();
            throw std::runtime_error("LLVM module verification failed:\n" + err);
        }
    }
    std::error_code ec;
    llvm::raw_fd_ostream dest(path, ec, llvm::sys::fs::OF_None);
    if (ec)
        throw std::runtime_error("cannot open object output: " + ec.message());

    llvm::legacy::PassManager pm;
    if (tm_->addPassesToEmitFile(pm, dest, nullptr, llvm::CodeGenFileType::ObjectFile))
        throw std::runtime_error("LLVM cannot emit object file for this target");

    pm.run(*llvmMod_);
    dest.flush();
}

// -----------------------------------------------------------------------
// Symbol-table helpers
// -----------------------------------------------------------------------
bool CodeGen::refersToUniverse(const Designator& d) {
    return d.module.empty() && std::ranges::none_of(scopes_, [&](const Scope& scope) {
               auto it = scope.find(d.ident);
               return it != scope.end() && it->second.reached;
           });
}

CodeGen::Symbol* CodeGen::lookupSym(const std::string& name) {
    for (auto& scope : scopes_ | std::views::reverse) {
        auto it = scope.find(name);
        if (it != scope.end())
            return &it->second;
    }
    return nullptr;
}

llvm::AllocaInst* CodeGen::createEntryAlloca(llvm::Function* fn, llvm::Type* t,
                                             const std::string& name) {
    llvm::IRBuilder<> tmp(&fn->getEntryBlock(), fn->getEntryBlock().begin());
    return tmp.CreateAlloca(t, nullptr, name);
}

bool CodeGen::blockTerminated() {
    auto* bb = b_->GetInsertBlock();
    return bb && bb->getTerminator() != nullptr;
}

llvm::Value* CodeGen::coerce(llvm::Value* v, llvm::Type* tgt) {
    if (!v || !tgt || v->getType() == tgt)
        return v;
    // Null pointer to any pointer type
    if (tgt->isPointerTy() && llvm::isa<llvm::ConstantPointerNull>(v))
        return llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(tgt));
    // Integer widen/narrow. BOOLEAN (i1), CHAR and BYTE (i8) are unsigned and
    // zero-extend; INTEGER widens with sign extension.
    if (v->getType()->isIntegerTy() && tgt->isIntegerTy()) {
        unsigned from = v->getType()->getIntegerBitWidth();
        if (from <= 8 && tgt->getIntegerBitWidth() > from)
            return b_->CreateZExt(v, tgt);
        return b_->CreateSExtOrTrunc(v, tgt);
    }
    // REAL width conversion (e.g. 32-bit REAL passed to Out_Real(double))
    if (v->getType()->isFloatingPointTy() && tgt->isFloatingPointTy())
        return b_->CreateFPCast(v, tgt);
    return v;
}

llvm::IntegerType* CodeGen::intTy() {
    return int32_ ? llvm::Type::getInt32Ty(ctx_) : llvm::Type::getInt64Ty(ctx_);
}

llvm::ConstantInt* CodeGen::intConst(int64_t v) {
    unsigned bits = intTy()->getBitWidth();
    auto u = static_cast<uint64_t>(v);
    if (bits < 64)
        u &= (uint64_t(1) << bits) - 1; // wrap, as RISC5 does for 32-bit literals
    return llvm::ConstantInt::get(ctx_, llvm::APInt(bits, u));
}

llvm::Type* CodeGen::realTy() {
    return int32_ ? llvm::Type::getFloatTy(ctx_) : llvm::Type::getDoubleTy(ctx_);
}

llvm::PointerType* CodeGen::ptrTy() {
    return llvm::PointerType::get(ctx_, 0);
}

std::vector<ProcParam> CodeGen::paramsOf(const FormalParameters* fp) {
    std::vector<ProcParam> ps;
    if (!fp)
        return ps;
    for (auto& sec : fp->sections) {
        OberonTypePtr ot = resolveType(*sec.formalType);
        for (auto& n : sec.names)
            ps.push_back({sec.isVar, n, ot});
    }
    return ps;
}

std::vector<CodeGen::Formal> CodeGen::makeFormals(const std::vector<ProcParam>& params) {
    std::vector<Formal> fs;
    for (auto& p : params) {
        Formal f;
        f.type = p.type;
        TypeKind k = p.type ? p.type->kind : TypeKind::Integer;
        bool open = k == TypeKind::Array && p.type->isOpen;
        f.byRef = p.isVar || k == TypeKind::Array || k == TypeKind::Record;
        if (open)
            f.hidden = Hidden::Len;
        else if (p.isVar && k == TypeKind::Record)
            f.hidden = Hidden::Tag;
        fs.push_back(std::move(f));
    }
    return fs;
}

void CodeGen::formalLLVMTypes(const std::vector<Formal>& fs, std::vector<llvm::Type*>& out) {
    for (auto& f : fs) {
        bool open = f.hidden == Hidden::Len;
        llvm::Type* lt = open ? toLLVM(f.type->elem) : toLLVM(f.type);
        out.push_back(f.byRef ? ptrTy() : lt);
        if (f.hidden == Hidden::Len)
            out.push_back(llvm::Type::getInt64Ty(ctx_));
        if (f.hidden == Hidden::Tag)
            out.push_back(ptrTy());
    }
}

// -----------------------------------------------------------------------
// Type system helpers
// -----------------------------------------------------------------------
void CodeGen::registerBuiltins() {
    auto make = [](TypeKind k, const std::string& n) {
        auto t = std::make_shared<OberonType>();
        t->kind = k;
        t->name = n;
        return t;
    };
    typeTable_["INTEGER"] = make(TypeKind::Integer, "INTEGER");
    typeTable_["LONGINT"] = make(TypeKind::Integer, "LONGINT"); // Project Oberon compat alias
    typeTable_["REAL"] = make(TypeKind::Real, "REAL");
    typeTable_["BOOLEAN"] = make(TypeKind::Boolean, "BOOLEAN");
    typeTable_["CHAR"] = make(TypeKind::Char, "CHAR");
    typeTable_["BYTE"] = make(TypeKind::Byte, "BYTE");
    typeTable_["SET"] = make(TypeKind::Set, "SET");
    typeTable_["STRING"] = make(TypeKind::String, "STRING");
    typeTable_["LONGREAL"] = typeTable_["REAL"]; // Project Oberon compat alias
}

OberonTypePtr CodeGen::resolveTypeName(const std::string& mod, const std::string& name) {
    if (!mod.empty()) {
        // Try alias-qualified lookup first: "ModAlias_TypeName".
        // Exported types from imported modules are registered under this key
        // by loadModuleInterface.
        auto it = typeTable_.find(mod + "_" + name);
        if (it != typeTable_.end())
            return it->second;
    }
    // Fall back to unqualified lookup (built-ins and local types).
    auto it = typeTable_.find(name);
    if (it != typeTable_.end())
        return it->second;
    error("unknown type: " + (mod.empty() ? name : mod + "." + name));
}

OberonTypePtr CodeGen::resolveType(const TypeExpr& te) {
    if (auto* q = dynamic_cast<const QualIdentType*>(&te))
        return resolveTypeName(q->module, q->ident);

    if (auto* a = dynamic_cast<const ArrayTypeExpr*>(&te)) {
        auto t = std::make_shared<OberonType>();
        t->kind = TypeKind::Array;
        t->isOpen = a->lengths.empty();
        if (!t->isOpen) {
            // Use the last dimension as the innermost array, then wrap outward
            t->length = evalConstInt(*a->lengths.back());
        }
        t->elem = resolveType(*a->elemType);
        // For multi-dimensional: ARRAY d0, d1 OF T → ARRAY d0 OF (ARRAY d1 OF T)
        // The first pass above built the innermost ARRAY d_last OF T.
        // Now wrap from second-to-last dimension down to the first.
        if (!t->isOpen && a->lengths.size() > 1) {
            for (const auto& len : a->lengths | std::views::reverse | std::views::drop(1)) {
                auto outer = std::make_shared<OberonType>();
                outer->kind = TypeKind::Array;
                outer->length = evalConstInt(*len);
                outer->elem = t;
                t = outer;
            }
        }
        return t;
    }

    if (auto* r = dynamic_cast<const RecordTypeExpr*>(&te)) {
        auto t = std::make_shared<OberonType>();
        t->kind = TypeKind::Record;
        t->baseName = r->baseIdent;
        t->baseModule = r->baseModule;
        for (auto& fl : r->fields)
            for (auto& fn : fl.names)
                t->fields.push_back({fn, resolveType(*fl.type)});
        // Prepend inherited fields from the base record so that fieldIndex()
        // and LLVM struct indices match for both own and inherited fields.
        if (!r->baseIdent.empty()) {
            OberonTypePtr base = resolveTypeName(r->baseModule, r->baseIdent);
            if (base && base->kind == TypeKind::Record && !base->fields.empty())
                t->fields.insert(t->fields.begin(), base->fields.begin(), base->fields.end());
        }
        return t;
    }

    if (auto* p = dynamic_cast<const PointerTypeExpr*>(&te)) {
        auto t = std::make_shared<OberonType>();
        t->kind = TypeKind::Pointer;
        // If the base is a QualIdent we may not have defined it yet; record the name
        if (auto* q = dynamic_cast<const QualIdentType*>(p->base.get())) {
            t->ptrBaseName = q->ident;
            // Try to resolve now; if not found, we'll resolve in fillTypeDecls
            auto it = typeTable_.find(q->ident);
            if (it != typeTable_.end())
                t->ptrBase = it->second;
        } else {
            t->ptrBase = resolveType(*p->base);
        }
        return t;
    }

    if (auto* pt = dynamic_cast<const ProcedureTypeExpr*>(&te)) {
        auto t = std::make_shared<OberonType>();
        t->kind = TypeKind::Procedure;
        if (pt->params) {
            t->params = paramsOf(&*pt->params);
            if (!pt->params->retIdent.empty())
                t->retType = resolveTypeName(pt->params->retModule, pt->params->retIdent);
        }
        return t;
    }

    error("unsupported type expression");
}

llvm::Type* CodeGen::toLLVM(OberonTypePtr t) {
    if (!t)
        return llvm::Type::getVoidTy(ctx_);
    auto it = llvmTypeCache_.find(t.get());
    if (it != llvmTypeCache_.end())
        return it->second;

    // Keep this type alive for the lifetime of CodeGen so the cache key (raw
    // pointer) stays valid even after the caller's shared_ptr goes out of scope.
    liveTypes_.push_back(t);

    llvm::Type* result = nullptr;
    switch (t->kind) {
    case TypeKind::Integer:
    case TypeKind::Set:
        result = intTy();
        break;
    case TypeKind::Real:
        result = realTy();
        break;
    case TypeKind::Boolean:
        result = llvm::Type::getInt1Ty(ctx_);
        break;
    case TypeKind::Char:
    case TypeKind::Byte:
        result = llvm::Type::getInt8Ty(ctx_);
        break;
    case TypeKind::Nil:
    case TypeKind::String:
        result = ptrTy();
        break;
    case TypeKind::Array:
        if (t->isOpen)
            // Open arrays passed as raw element pointer
            result = ptrTy();
        else
            result = llvm::ArrayType::get(toLLVM(t->elem), static_cast<uint64_t>(t->length));
        break;
    case TypeKind::Record: {
        // Check if we already have a named struct in the module
        auto* named = llvm::StructType::getTypeByName(ctx_, modName_ + "_" + t->name);
        if (named) {
            result = named;
            break;
        }
        // Create anonymous struct on the fly
        result = llvm::StructType::get(ctx_, fieldLLVMTypes(*t));
        break;
    }
    case TypeKind::Pointer:
    case TypeKind::Procedure:
        result = ptrTy();
        break;
    }
    if (result)
        llvmTypeCache_[t.get()] = result;
    return result;
}

// The LLVM types of a record's fields, in order.
std::vector<llvm::Type*> CodeGen::fieldLLVMTypes(const OberonType& record) {
    return record.fields |
           std::views::transform([this](const RecordField& f) { return toLLVM(f.type); }) |
           std::ranges::to<std::vector>();
}

llvm::FunctionType* CodeGen::toLLVMFunctionType(OberonTypePtr t) {
    assert(t && t->kind == TypeKind::Procedure);
    std::vector<llvm::Type*> pts;
    formalLLVMTypes(makeFormals(t->params), pts);
    auto* rty = t->retType ? toLLVM(t->retType) : llvm::Type::getVoidTy(ctx_);
    return llvm::FunctionType::get(rty, pts, false);
}

// -----------------------------------------------------------------------
// Pass 1: register forward-declared LLVM struct types for all RECORDs
// -----------------------------------------------------------------------
void CodeGen::registerTypeDecls(const std::vector<TypeDecl>& decls) {
    for (auto& td : decls) {
        auto* re = dynamic_cast<const RecordTypeExpr*>(td.type.get());
        if (!re)
            continue;
        std::string llvmName = modName_ + "_" + td.name;
        if (!llvm::StructType::getTypeByName(ctx_, llvmName)) {
            auto* st = llvm::StructType::create(ctx_, llvmName);
            // Build the OberonType stub so forward pointers can reference it
            auto ot = std::make_shared<OberonType>();
            ot->kind = TypeKind::Record;
            ot->name = td.name;
            // Procedure-local types are qualified by the enclosing procedure.
            ot->tdName = (curFunc_ ? curFunc_->getName().str() : modName_) + "_" + td.name + "__td";
            typeTable_[td.name] = ot;
            // Cache the LLVM type immediately
            llvmTypeCache_[ot.get()] = st;
        }
    }
}

// -----------------------------------------------------------------------
// Pass 2: fill in struct bodies and resolve pointer forward-references
// -----------------------------------------------------------------------
void CodeGen::fillTypeDecls(const std::vector<TypeDecl>& decls) {
    for (auto& td : decls) {
        OberonTypePtr ot = resolveType(*td.type);
        ot->name = td.name;

        // If we already registered a stub, fill the LLVM struct body
        if (ot->kind == TypeKind::Record) {
            auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
                llvm::StructType::getTypeByName(ctx_, modName_ + "_" + td.name));
            if (st && st->isOpaque()) {
                st->setBody(fieldLLVMTypes(*ot));
            }
            // Update the cached Oberon type entry with the filled-in one
            auto existing = typeTable_.find(td.name);
            if (existing != typeTable_.end()) {
                // Merge fields into the existing stub
                existing->second->fields = ot->fields;
                existing->second->baseName = ot->baseName;
                existing->second->baseModule = ot->baseModule;
                emitTypeDescriptor(existing->second);
            } else {
                typeTable_[td.name] = ot;
            }
        } else {
            typeTable_[td.name] = ot;
        }
    }

    // Resolve pointer forward-references
    for (auto& [name, ot] : typeTable_) {
        if (ot->kind == TypeKind::Pointer && !ot->ptrBase && !ot->ptrBaseName.empty()) {
            auto it = typeTable_.find(ot->ptrBaseName);
            if (it != typeTable_.end()) {
                ot->ptrBase = it->second;
            }
        }
    }
}

// -----------------------------------------------------------------------
// Import declarations
// Declares external C functions matching the runtime library.
// -----------------------------------------------------------------------
// Declares a runtime function (external linkage, implemented in the host or
// bare-metal runtime) and records it in extFuncs_ under its name.
void CodeGen::declareRuntime(const std::string& name, llvm::Type* ret,
                             llvm::ArrayRef<llvm::Type*> params) {
    auto* ft = llvm::FunctionType::get(ret, params, false);
    extFuncs_[name] =
        llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, llvmMod_.get());
}

void CodeGen::genImports(const std::vector<ImportEntry>& imports) {
    auto* voidTy = llvm::Type::getVoidTy(ctx_);
    auto* p = ptrTy();
    auto* i64 = llvm::Type::getInt64Ty(ctx_);
    auto* dbl = llvm::Type::getDoubleTy(ctx_);

    // NEW and ASSERT are built-ins that need no IMPORT, so their runtime
    // functions are always declared; Out_*, In_* and HAL_* only when their
    // module is imported.
    declareRuntime("Oberon_NEW", p, {i64});
    declareRuntime("Oberon_Trap", voidTy, {});

    for (auto& imp : imports) {
        std::string modAlias = imp.alias.empty() ? imp.name : imp.alias;
        importedModules_.insert(modAlias);
        std::string mod = imp.name;

        if (mod == "Out") {
            declareRuntime("Out_String", voidTy, {p});
            declareRuntime("Out_Ln", voidTy, {});
            declareRuntime("Out_Int", voidTy, {i64, i64});
            declareRuntime("Out_Real", voidTy, {dbl, i64});
            declareRuntime("Out_Char", voidTy, {llvm::Type::getInt8Ty(ctx_)});
        } else if (mod == "In") {
            declareRuntime("In_Int", voidTy, {p});
            declareRuntime("In_Real", voidTy, {p});
            declareRuntime("In_Char", voidTy, {p});
            // With --int32, INTEGER and REAL variables are narrower than the
            // runtime's int64_t*/double* parameters: call through private
            // wrappers that read into a full-width temporary and narrow it.
            if (int32_) {
                auto wrap = [&](const char* name, llvm::Type* wide, llvm::Type* narrow) {
                    llvm::Function* rt = extFuncs_[name];
                    auto* fn =
                        llvm::Function::Create(llvm::FunctionType::get(voidTy, {p}, false),
                                               llvm::Function::InternalLinkage,
                                               std::string(name) + "_narrow", llvmMod_.get());
                    llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx_, "entry", fn));
                    auto* tmp = b.CreateAlloca(wide);
                    b.CreateStore(llvm::Constant::getNullValue(wide), tmp);
                    b.CreateCall(rt, {tmp});
                    llvm::Value* v = b.CreateLoad(wide, tmp);
                    v = wide->isIntegerTy() ? b.CreateTrunc(v, narrow) : b.CreateFPTrunc(v, narrow);
                    b.CreateStore(v, fn->getArg(0));
                    b.CreateRetVoid();
                    extFuncs_[name] = fn;
                };
                wrap("In_Int", i64, intTy());
                wrap("In_Real", dbl, realTy());
            }
            // In_* take their single argument by reference (VAR).
            for (auto* n : {"In_Int", "In_Real", "In_Char"}) {
                Formal f;
                f.byRef = true;
                formals_[extFuncs_[n]] = {f};
            }
        } else if (mod == "HAL") {
            // Hardware abstraction layer, implemented by the bare-metal
            // runtime (runtime/hal.hpp names the layer behind each
            // function: arch, board or shared). All values are i64.
            struct HalFn {
                const char* name;
                unsigned nargs;
                bool returns;
            };
            static constexpr HalFn halFns[] = {
                {"HAL_FramebufferBase", 0, true}, {"HAL_HeapOrigin", 0, true},
                {"HAL_MemLimit", 0, true},        {"HAL_Time", 0, true},
                {"HAL_Mouse", 0, true},           {"HAL_Keyboard", 0, true},
                {"HAL_ReadSector", 2, false},     {"HAL_WriteSector", 2, false},
            };
            for (auto& h : halFns)
                declareRuntime(h.name, h.returns ? i64 : voidTy,
                               std::vector<llvm::Type*>(h.nargs, i64));
        }
        // SYSTEM: all procedures are compiler intrinsics — no runtime declarations
        else if (mod == "SYSTEM") {
            sysAlias_ = modAlias;
        }
        // Other (user-defined) modules: parse source and declare exported procs
        else {
            loadModuleInterface(modAlias, mod);
        }
    }
}

// -----------------------------------------------------------------------
// Load an imported user-defined module's interface by parsing its source
// -----------------------------------------------------------------------
void CodeGen::loadModuleInterface(const std::string& alias, const std::string& modName) {
    // Each alias is loaded once. It is marked before its imports are loaded,
    // which also stops the recursion on an import cycle.
    if (!loadedAliases_.insert(alias).second)
        return;

    // Search for ModuleName.Mod in the module search paths
    std::string source;
    bool found = false;
    for (auto& dir : modulePaths_) {
        std::string path = dir + "/" + modName + ".Mod";
        std::ifstream f(path);
        if (f) {
            std::ostringstream ss;
            ss << f.rdbuf();
            source = ss.str();
            found = true;
            break;
        }
    }
    if (!found)
        return; // silently skip; errors will surface at link time

    // List the module once, after the modules it imports, so that it is
    // initialised after them (as Project Oberon's Modules.Load does).
    auto listModule = [&] {
        if (!std::ranges::contains(loadedUserModules_ | std::views::values, modName))
            loadedUserModules_.push_back({alias, modName});
    };

    // Parse the module to extract exported procedure signatures
    Module importedMod;
    try {
        Lexer lex(source, modName + ".Mod");
        Parser parser(lex);
        importedMod = parser.parseModule();
    } catch (...) {
        listModule(); // still linked: compiling it reports the parse error
        return;
    }

    // Recursively load this module's own imports before processing its types.
    // This ensures transitively-needed types (e.g. Files.Rider used in Texts'
    // Reader record) are in typeTable_ when resolveType runs below.
    for (auto& imp : importedMod.imports) {
        if (imp.name == "SYSTEM" || imp.name == "Out" || imp.name == "In")
            continue;
        // Returns at once if this name is already loaded or being loaded.
        loadModuleInterface(imp.name, imp.name);
        // Don't add to importedModules_: the current (top-level) module didn't
        // explicitly import this transitive dependency.
    }
    listModule();

    // Import exported constants as compile-time values in the symbol table.
    // A qualified name in them names one of this module's own imports.
    std::set<std::string> ownImports;
    for (auto& imp : importedMod.imports)
        ownImports.insert(imp.name);
    struct RestoreConstModules {
        CodeGen& cg;
        const std::set<std::string>* saved;
        ~RestoreConstModules() {
            cg.constModules_ = saved;
        }
    } restore{*this, std::exchange(constModules_, &ownImports)};
    std::vector<std::string> importTempConstKeys;
    for (auto& cd : importedMod.decls.consts) {
        if (!cd.exported)
            continue;
        std::string symKey = alias + "_" + cd.name;
        if (lookupSym(symKey))
            continue;
        if (auto c = foldConst(*cd.value)) {
            Symbol sym;
            sym.isConst = true;
            sym.type = c->type;
            sym.llvmVal = c->value;
            addSym(symKey, sym); // copy; we also register the short name below
            // Register under the short name so that Pass 2 resolveType/evalConstInt
            // can resolve unqualified references (e.g. "FnLength" in the expression
            // "ARRAY FnLength OF CHAR" appearing inside the imported module's source).
            if (!lookupSym(cd.name)) {
                addSym(cd.name, std::move(sym));
                importTempConstKeys.push_back(cd.name);
            }
        } // a constant not folded here is left out
    }

    // -----------------------------------------------------------------------
    // Import exported TYPE declarations (must happen before procedure
    // declarations so resolveType can resolve parameter types).
    //
    // Two-pass approach (mirrors registerTypeDecls / fillTypeDecls):
    //
    // Pass 1 — create stubs for every exported type, registered under both
    //   the alias-qualified key ("alias_TypeName", permanent) and a short key
    //   ("TypeName", temporary).  The short key lets resolveType resolve
    //   intra-module references (e.g. PointPtr → Point) during Pass 2.
    //
    // Pass 2 — call resolveType to fill in field lists, base types, etc.
    //   Short-key entries are removed afterwards to avoid polluting the
    //   current module's namespace (but are kept alive through variable and
    //   procedure declarations below).
    // -----------------------------------------------------------------------

    std::vector<std::string> importTempKeys; // short names removed after import

    // Adds ot under "alias_short" (permanent) and "short" (temporary).
    auto addStub = [&](const std::string& shortName, OberonTypePtr ot) {
        std::string qualKey = alias + "_" + shortName;
        if (!typeTable_.contains(qualKey))
            typeTable_[qualKey] = ot;
        if (!typeTable_.contains(shortName)) {
            typeTable_[shortName] = ot;
            importTempKeys.push_back(shortName);
        }
    };

    // Pass 1: register minimal stubs so forward references resolve in Pass 2.
    // Non-exported types are also processed so that exported types that reference
    // them (e.g. SectorTable uses non-exported DiskAdr) can be resolved in Pass 2.
    for (auto& td : importedMod.decls.types) {
        std::string qualKey = alias + "_" + td.name;
        if (td.exported && typeTable_.contains(qualKey))
            continue;

        OberonTypePtr stub = std::make_shared<OberonType>();
        stub->name = td.name;

        if (dynamic_cast<const RecordTypeExpr*>(td.type.get())) {
            stub->kind = TypeKind::Record;
            stub->tdName = modName + "_" + td.name + "__td";
            if (td.exported) {
                // Named LLVM struct only for exported types (imported by name).
                if (!llvm::StructType::getTypeByName(ctx_, qualKey))
                    llvm::StructType::create(ctx_, qualKey);
                llvmTypeCache_[stub.get()] = llvm::StructType::getTypeByName(ctx_, qualKey);
            }
        } else if (auto* p = dynamic_cast<const PointerTypeExpr*>(td.type.get())) {
            stub->kind = TypeKind::Pointer;
            if (auto* q = dynamic_cast<const QualIdentType*>(p->base.get()))
                stub->ptrBaseName = q->ident;
        } else if (dynamic_cast<const ProcedureTypeExpr*>(td.type.get())) {
            stub->kind = TypeKind::Procedure;
        } else if (dynamic_cast<const ArrayTypeExpr*>(td.type.get())) {
            stub->kind = TypeKind::Array;
        } else if (auto* q = dynamic_cast<const QualIdentType*>(td.type.get())) {
            // Type alias (e.g. "DiskAdr = INTEGER"): resolve to target if available.
            auto it = typeTable_.find(q->ident);
            if (it == typeTable_.end())
                continue;
            stub = it->second;
        } else {
            continue; // unsupported — skip
        }

        if (td.exported) {
            addStub(td.name, stub); // permanent alias_Name + temporary short name
        } else if (!typeTable_.contains(td.name)) {
            typeTable_[td.name] = stub; // temporary short name only
            importTempKeys.push_back(td.name);
        }
    }

    // Pass 2: fill in type bodies now that all stubs are visible by short name.
    for (auto& td : importedMod.decls.types) {
        if (!td.exported)
            continue;
        std::string qualKey = alias + "_" + td.name;
        auto existIt = typeTable_.find(qualKey);
        if (existIt == typeTable_.end())
            continue;
        OberonTypePtr& stub = existIt->second;

        try {
            OberonTypePtr filled = resolveType(*td.type);
            filled->name = td.name;

            if (stub->kind == TypeKind::Record) {
                // Fill the LLVM named-struct body (was opaque after Pass 1).
                auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
                    llvm::StructType::getTypeByName(ctx_, qualKey));
                if (st && st->isOpaque()) {
                    std::vector<llvm::Type*> elts = fieldLLVMTypes(*filled);
                    if (!elts.empty())
                        st->setBody(elts);
                }
                // Update the stub in-place (other types may already hold a
                // shared_ptr to it, so we must not replace the object).
                stub->fields = std::move(filled->fields);
                stub->baseName = std::move(filled->baseName);
                stub->baseModule = std::move(filled->baseModule);
            } else if (stub->kind == TypeKind::Pointer) {
                stub->ptrBase = filled->ptrBase;
                stub->ptrBaseName = filled->ptrBaseName;
            } else if (stub->kind == TypeKind::Procedure) {
                stub->params = std::move(filled->params);
                stub->retType = std::move(filled->retType);
            } else if (stub->kind == TypeKind::Array) {
                stub->isOpen = filled->isOpen;
                stub->length = filled->length;
                stub->elem = std::move(filled->elem);
            }
        } catch (...) {
            // Dependency unavailable (e.g. type from a transitively imported
            // module that wasn't loaded).  Leave the stub as-is; callers that
            // actually use this type will get a more specific error.
        }
    }

    // Declare each exported procedure as an external LLVM function.
    // Types are now resolved, so we can use resolveType for parameter types
    // and apply the same conventions as declareProcs (array-as-pointer,
    // open-array hidden length, openArrayFormals_ registration).
    for (auto& pd : importedMod.decls.procs) {
        if (!pd->exported)
            continue;

        std::string fname = modName + "_" + pd->name;
        if (llvmMod_->getFunction(fname))
            continue; // already declared

        std::vector<Formal> fs = makeFormals(paramsOf(pd->params ? &*pd->params : nullptr));
        std::vector<llvm::Type*> paramTys;
        formalLLVMTypes(fs, paramTys);

        OberonTypePtr retOT;
        llvm::Type* retTy = llvm::Type::getVoidTy(ctx_);
        if (pd->params && !pd->params->retIdent.empty()) {
            retOT = resolveTypeName(pd->params->retModule, pd->params->retIdent);
            retTy = toLLVM(retOT);
        }

        auto* ft = llvm::FunctionType::get(retTy, paramTys, false);
        auto* fn =
            llvm::Function::Create(ft, llvm::Function::ExternalLinkage, fname, llvmMod_.get());
        formals_[fn] = std::move(fs);
        procRetTypes_[fn] = retOT;
        extFuncs_[alias + "_" + pd->name] = fn;

        // Register as "alias_Name" too, as declareProcs does for the module's
        // own procedures, so the procedure can be used as a value
        // (f := Mod.Proc) and not only called.
        std::string symKey = alias + "_" + pd->name;
        if (!lookupSym(symKey)) {
            auto procTy = std::make_shared<OberonType>();
            procTy->kind = TypeKind::Procedure;
            Symbol sym;
            sym.type = procTy;
            sym.llvmVal = fn;
            sym.isConst = true;
            addSym(symKey, std::move(sym));
        }
    }

    // Declare each exported variable as an external LLVM global.
    // Register in the symbol table as "alias_varName" so genAddr can find it.
    for (auto& vd : importedMod.decls.vars) {
        for (size_t ni = 0; ni < vd.names.size(); ++ni) {
            if (ni < vd.exported.size() && !vd.exported[ni])
                continue;
            const std::string& vname = vd.names[ni];
            std::string gname = modName + "_" + vname;
            std::string symKey = alias + "_" + vname;
            if (lookupSym(symKey))
                continue; // already registered

            // Resolve the Oberon type and corresponding LLVM type.
            // resolveType handles QualIdentType (e.g. Viewers.Viewer → "Viewers_Viewer"
            // permanent key) and inline records (e.g. Oberon.Par's RECORD … END).
            OberonTypePtr oty;
            try {
                oty = resolveType(*vd.type);
            } catch (...) {
            }
            if (!oty)
                oty = typeTable_["INTEGER"];
            llvm::Type* lt = toLLVM(oty);

            // Create (or reuse) an external global variable declaration
            auto* gv = llvmMod_->getGlobalVariable(gname);
            if (!gv)
                gv = new llvm::GlobalVariable(*llvmMod_, lt,
                                              /*isConst=*/false, llvm::GlobalValue::ExternalLinkage,
                                              /*init=*/nullptr, gname);

            Symbol sym;
            sym.type = oty;
            sym.llvmVal = gv;
            addSym(symKey, std::move(sym));
        }
    }

    // Remove temporary short-name entries so they don't collide with the
    // current module's own declarations.
    for (auto& k : importTempKeys)
        typeTable_.erase(k);
    for (auto& k : importTempConstKeys)
        scopes_.back().erase(k);

    // Resolve any pointer forward-references that Pass 2 left unresolved
    // (happens when the pointer's base type wasn't yet a stub when the pointer
    // type was filled in, e.g. due to declaration order).
    // Only iterate over the types we just imported (alias_ prefix) to avoid
    // triggering infinite recursion through unrelated types in typeTable_.
    std::string aliasPrefix = alias + "_";
    for (auto& [name, ot] : typeTable_) {
        if (name.substr(0, aliasPrefix.size()) != aliasPrefix)
            continue;
        if (ot->kind != TypeKind::Pointer || ot->ptrBase || ot->ptrBaseName.empty())
            continue;
        // Prefer the alias-qualified base, fall back to unqualified.
        auto it = typeTable_.find(alias + "_" + ot->ptrBaseName);
        if (it == typeTable_.end())
            it = typeTable_.find(ot->ptrBaseName);
        if (it != typeTable_.end()) {
            ot->ptrBase = it->second;
        }
    }
}

// -----------------------------------------------------------------------
// Constant declarations
// -----------------------------------------------------------------------
void CodeGen::genConstDecls(const std::vector<ConstDecl>& decls) {
    for (auto& cd : decls) {
        Symbol sym;
        sym.isConst = true;
        if (auto c = foldConst(*cd.value)) {
            sym.type = c->type;
            sym.llvmVal = c->value;
        } else {
            // The same rule in a procedure as at module level.
            error("CONST " + cd.name + " is not a constant expression");
        }
        addSym(cd.name, std::move(sym));
    }
}

// -----------------------------------------------------------------------
// Variable declarations
// -----------------------------------------------------------------------
void CodeGen::genVarDecls(const std::vector<VarDecl>& decls, bool global) {
    for (auto& vd : decls) {
        OberonTypePtr ot = resolveType(*vd.type);
        llvm::Type* lt = toLLVM(ot);

        for (size_t ni = 0; ni < vd.names.size(); ++ni) {
            const auto& name = vd.names[ni];
            bool exported = (ni < vd.exported.size()) && vd.exported[ni];

            Symbol sym;
            sym.type = ot;
            sym.isConst = false;

            if (global) {
                // Module-level: create a global variable.
                // Exported vars use ExternalLinkage so other modules can link to them.
                std::string gname = modName_ + "_" + name;
                llvm::Constant* init = nullptr;
                if (lt->isIntegerTy())
                    init = llvm::ConstantInt::get(lt, 0);
                else if (lt->isFloatingPointTy())
                    init = llvm::ConstantFP::get(lt, 0.0);
                else if (lt->isPointerTy())
                    init = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(lt));
                else
                    init = llvm::ConstantAggregateZero::get(lt);

                auto linkage = exported ? llvm::GlobalValue::ExternalLinkage
                                        : llvm::GlobalValue::InternalLinkage;
                auto* gv = new llvm::GlobalVariable(*llvmMod_, lt, false, linkage, init, gname);
                sym.llvmVal = gv;
            } else {
                // Procedure-local: create an alloca in the function entry block
                sym.llvmVal = createEntryAlloca(curFunc_, lt, name);
                // Zero-initialize
                b_->CreateStore(llvm::Constant::getNullValue(lt), sym.llvmVal);
            }
            addSym(name, std::move(sym));
        }
    }
}

// -----------------------------------------------------------------------
// Procedure declarations (forward pass – declare LLVM functions only)
// -----------------------------------------------------------------------
void CodeGen::declareProcs(const std::vector<std::shared_ptr<ProcDecl>>& procs) {
    for (auto& pd : procs) {
        std::string fname = modName_ + "_" + pd->name;

        // Build LLVM parameter types. Open arrays (ARRAY OF T) are passed as
        // ptr + hidden i64 length; VAR records as ptr + hidden type tag.
        std::vector<Formal> fs = makeFormals(paramsOf(pd->params ? &*pd->params : nullptr));
        std::vector<llvm::Type*> paramTys;
        formalLLVMTypes(fs, paramTys);
        OberonTypePtr retOT;
        llvm::Type* retTy = llvm::Type::getVoidTy(ctx_);
        if (pd->params && !pd->params->retIdent.empty()) {
            retOT = resolveTypeName(pd->params->retModule, pd->params->retIdent);
            retTy = toLLVM(retOT);
        }

        auto* ft = llvm::FunctionType::get(retTy, paramTys, false);
        auto* fn =
            llvm::Function::Create(ft, llvm::Function::ExternalLinkage, fname, llvmMod_.get());
        formals_[fn] = std::move(fs);
        procRetTypes_[fn] = retOT;

        // Register in symbol table so the procedure can be used as a first-class
        // value (e.g. assigned to a procedure variable: p.handler := MyProc).
        if (!lookupSym(pd->name)) {
            auto procTy = std::make_shared<OberonType>();
            procTy->kind = TypeKind::Procedure;
            Symbol sym;
            sym.type = procTy;
            sym.llvmVal = fn;
            sym.isConst = true;
            sym.reached = false; // until genProc reaches its heading
            addSym(pd->name, std::move(sym));
        }
    }
}

// -----------------------------------------------------------------------
// Full procedure body generation
// -----------------------------------------------------------------------
void CodeGen::genProc(const ProcDecl& pd) {
    std::string fname = modName_ + "_" + pd.name;
    auto* fn = llvmMod_->getFunction(fname);
    if (!fn)
        error("procedure not forward-declared: " + pd.name);
    // From its heading on, the procedure's name shadows a built-in.
    if (auto* sym = lookupSym(pd.name); sym && sym->llvmVal == fn)
        sym->reached = true;

    curFunc_ = fn;
    auto* entry = llvm::BasicBlock::Create(ctx_, "entry", fn);
    exitBlock_ = llvm::BasicBlock::Create(ctx_, "exit", fn);
    b_->SetInsertPoint(entry);

    pushScope();

    // Create return alloca if function returns a value
    retAlloca_ = nullptr;
    if (!fn->getReturnType()->isVoidTy())
        retAlloca_ = createEntryAlloca(fn, fn->getReturnType(), "retval");

    // Bind parameters
    if (pd.params) {
        auto argIt = fn->arg_begin();
        for (auto& sec : pd.params->sections) {
            OberonTypePtr ot = resolveType(*sec.formalType);
            for (auto& pname : sec.names) {
                Symbol sym;
                sym.type = ot;
                if (sec.isVar || ot->kind == TypeKind::Array || ot->kind == TypeKind::Record) {
                    // VAR or structured param: argument IS the pointer. (Structured
                    // value parameters are read-only in Oberon-07, so no copy.)
                    sym.llvmVal = &*argIt;
                    sym.isVar = true;
                    argIt->setName(pname);
                    ++argIt;
                    if (sec.isVar && ot->kind == TypeKind::Record) {
                        argIt->setName("__tag_" + pname);
                        sym.tagVal = &*argIt;
                        ++argIt;
                    }
                    addSym(pname, std::move(sym));
                    if (ot->kind == TypeKind::Array && ot->isOpen) {
                        // Bind the hidden length argument to "__len_<name>".
                        auto* lenAlloca =
                            createEntryAlloca(fn, llvm::Type::getInt64Ty(ctx_), "__len_" + pname);
                        b_->CreateStore(&*argIt, lenAlloca);
                        argIt->setName("__len_" + pname);
                        Symbol lenSym;
                        lenSym.type = typeTable_["INTEGER"];
                        lenSym.llvmVal = lenAlloca;
                        addSym("__len_" + pname, std::move(lenSym));
                        ++argIt;
                    }
                } else {
                    // Value param: create alloca, store argument
                    llvm::Type* lt = toLLVM(ot);
                    sym.llvmVal = createEntryAlloca(fn, lt, pname);
                    b_->CreateStore(&*argIt, sym.llvmVal);
                    argIt->setName(pname);
                    addSym(pname, std::move(sym));
                    ++argIt;
                }
            }
        }
    }

    // Nested declarations (call helpers directly — ProcDecl holds unique_ptrs, no copy)
    registerTypeDecls(pd.types);
    fillTypeDecls(pd.types);
    genConstDecls(pd.consts);
    genVarDecls(pd.vars, /*global=*/false);
    declareProcs(pd.procs);
    // Save context before generating nested procedures: each genProc call clobbers
    // curFunc_, exitBlock_, retAlloca_, and the IRBuilder insert point.
    {
        auto* savedFunc = fn;
        auto* savedExit = exitBlock_;
        auto* savedRet = retAlloca_;
        auto* savedInsertBB = entry; // the entry block of this proc

        for (auto& nestedProc : pd.procs)
            genProc(*nestedProc);

        curFunc_ = savedFunc;
        exitBlock_ = savedExit;
        retAlloca_ = savedRet;
        b_->SetInsertPoint(savedInsertBB);
    }

    // Body
    genStmts(pd.body);

    // Explicit RETURN expression (outside of statement list)
    if (pd.returnExpr && !blockTerminated()) {
        auto* v = genExpr(*pd.returnExpr);
        if (retAlloca_)
            b_->CreateStore(coerce(v, fn->getReturnType()), retAlloca_);
        b_->CreateBr(exitBlock_);
    } else if (!blockTerminated()) {
        b_->CreateBr(exitBlock_);
    }

    // Exit block: return value or void
    b_->SetInsertPoint(exitBlock_);
    if (retAlloca_)
        b_->CreateRet(b_->CreateLoad(fn->getReturnType(), retAlloca_));
    else
        b_->CreateRetVoid();

    popScope();
    curFunc_ = nullptr;
    exitBlock_ = nullptr;
    retAlloca_ = nullptr;
}

// -----------------------------------------------------------------------
// DeclarationSequence  (delegates to const/var/type/proc generators)
// -----------------------------------------------------------------------
void CodeGen::genDecls(const DeclarationSequence& ds, bool global) {
    genConstDecls(ds.consts); // must precede type/var resolution
    registerTypeDecls(ds.types);
    fillTypeDecls(ds.types);
    genVarDecls(ds.vars, global);
    declareProcs(ds.procs);
    for (auto& pd : ds.procs)
        genProc(*pd);
}

// -----------------------------------------------------------------------
// Top-level entry point
// -----------------------------------------------------------------------
void CodeGen::generate(const Module& mod) {
    registerBuiltins();
    pushScope(); // module scope

    genImports(mod.imports);
    genDecls(mod.decls, /*global=*/true);

    // Generate void oberon_main() from the module body, OR
    // void ModuleName_init() when compiled as an imported dependency.
    std::string mainFuncName = moduleInitOnly_ ? (modName_ + "_init") : "oberon_main";
    auto* mainTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx_), {}, false);
    auto* mainFn = llvm::Function::Create(mainTy, llvm::Function::ExternalLinkage, mainFuncName,
                                          llvmMod_.get());

    curFunc_ = mainFn;
    auto* entry = llvm::BasicBlock::Create(ctx_, "entry", mainFn);
    exitBlock_ = llvm::BasicBlock::Create(ctx_, "exit", mainFn);
    retAlloca_ = nullptr;
    b_->SetInsertPoint(entry);

    pushScope();

    // When generating oberon_main (not --init-only), call each imported user
    // module's init function in dependency order before running the module body.
    // This mirrors Oberon's module initialisation sequence.
    if (!moduleInitOnly_) {
        auto* initTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx_), {}, false);
        for (auto& [alias, depModName] : loadedUserModules_) {
            std::string initName = depModName + "_init";
            auto* initFn = llvmMod_->getFunction(initName);
            if (!initFn)
                initFn = llvm::Function::Create(initTy, llvm::Function::ExternalLinkage, initName,
                                                llvmMod_.get());
            b_->CreateCall(initFn, {});
        }
    }

    genStmts(mod.body);
    if (!blockTerminated())
        b_->CreateBr(exitBlock_);

    b_->SetInsertPoint(exitBlock_);
    b_->CreateRetVoid();
    popScope();

    curFunc_ = nullptr;
    exitBlock_ = nullptr;
    popScope(); // module scope
}

// -----------------------------------------------------------------------
// String literal helpers
// -----------------------------------------------------------------------
std::string CodeGen::parseStrContent(const std::string& raw) {
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
        return raw.substr(1, raw.size() - 2);
    // Hex char constant: digit{hexDigit}X  e.g. "0DX" → "\r"
    if (!raw.empty() && raw.back() == 'X') {
        std::string hex = raw.substr(0, raw.size() - 1);
        long v = std::strtol(hex.c_str(), nullptr, 16);
        return std::string(1, static_cast<char>(v));
    }
    return raw;
}

llvm::GlobalVariable* CodeGen::getOrCreateStrLit(const std::string& content) {
    auto it = strLiterals_.find(content);
    if (it != strLiterals_.end())
        return it->second;

    // [N+1 x i8], null-terminated
    auto* init = llvm::ConstantDataArray::getString(ctx_, content, /*AddNull=*/true);
    auto* gv = new llvm::GlobalVariable(*llvmMod_, init->getType(), true,
                                        llvm::GlobalValue::PrivateLinkage, init, ".str");
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    strLiterals_[content] = gv;
    return gv;
}

llvm::Value* CodeGen::strLitPtr(llvm::GlobalVariable* gv) {
    auto* zero = llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx_), 0);
    return b_->CreateInBoundsGEP(gv->getValueType(), gv, {zero, zero}, "str");
}

// -----------------------------------------------------------------------
// Literal parsing helpers
// -----------------------------------------------------------------------
int64_t CodeGen::parseIntLit(const std::string& raw) {
    if (!raw.empty() && raw.back() == 'H') {
        // Hex integer
        return static_cast<int64_t>(
            std::strtoull(raw.substr(0, raw.size() - 1).c_str(), nullptr, 16));
    }
    return static_cast<int64_t>(std::strtoll(raw.c_str(), nullptr, 10));
}

double CodeGen::parseRealLit(const std::string& raw) {
    return std::strtod(raw.c_str(), nullptr);
}

// Evaluate a compile-time constant integer expression.
// Handles integer literals and references to named integer constants.
// -----------------------------------------------------------------------
// Constant folding by type
// -----------------------------------------------------------------------
std::optional<CodeGen::ConstValue> CodeGen::foldConst(const Expr& e) {
    auto* setLL = llvm::cast<llvm::IntegerType>(toLLVM(typeTable_["SET"]));
    unsigned setBits = setLL->getBitWidth();
    uint64_t setMask = setBits >= 64 ? ~uint64_t(0) : (uint64_t(1) << setBits) - 1;

    auto boolean = [&](bool v) {
        return ConstValue{typeTable_["BOOLEAN"], llvm::ConstantInt::getBool(ctx_, v)};
    };
    auto integer = [&](int64_t v) { return ConstValue{typeTable_["INTEGER"], intConst(v)}; };
    auto real = [&](double v) {
        return ConstValue{typeTable_["REAL"], llvm::ConstantFP::get(realTy(), v)};
    };
    auto set = [&](uint64_t v) {
        return ConstValue{typeTable_["SET"], llvm::ConstantInt::get(setLL, v & setMask)};
    };
    auto kindOf = [](const ConstValue& c) { return c.type->kind; };
    auto intOf = [](const ConstValue& c) {
        return llvm::cast<llvm::ConstantInt>(c.value)->getSExtValue();
    };
    auto bitsOf = [](const ConstValue& c) {
        return llvm::cast<llvm::ConstantInt>(c.value)->getZExtValue();
    };
    auto realOf = [](const ConstValue& c) {
        llvm::APFloat v = llvm::cast<llvm::ConstantFP>(c.value)->getValueAPF();
        bool lost = false;
        v.convert(llvm::APFloat::IEEEdouble(), llvm::APFloat::rmNearestTiesToEven, &lost);
        return v.convertToDouble();
    };
    // Wrapping integer arithmetic, as at run time (no signed overflow in C++).
    auto wrap = [](uint64_t v) { return static_cast<int64_t>(v); };

    if (auto* il = dynamic_cast<const IntLitExpr*>(&e))
        return integer(parseIntLit(il->raw));
    if (auto* rl = dynamic_cast<const RealLitExpr*>(&e))
        return real(parseRealLit(rl->raw));
    if (auto* sl = dynamic_cast<const StringLitExpr*>(&e)) {
        std::string content = parseStrContent(sl->raw);
        bool isHexChar = !sl->raw.empty() && sl->raw.back() == 'X';
        if (isHexChar || content.size() == 1) { // a CHAR constant
            unsigned char cv = content.empty() ? '\0' : static_cast<unsigned char>(content[0]);
            return ConstValue{typeTable_["CHAR"],
                              llvm::ConstantInt::get(llvm::Type::getInt8Ty(ctx_), cv)};
        }
        auto t = std::make_shared<OberonType>();
        t->kind = TypeKind::String;
        t->name = "STRING";
        return ConstValue{t, getOrCreateStrLit(content)};
    }
    if (dynamic_cast<const TrueExpr*>(&e))
        return boolean(true);
    if (dynamic_cast<const FalseExpr*>(&e))
        return boolean(false);
    if (dynamic_cast<const NilExpr*>(&e)) {
        auto t = std::make_shared<OberonType>();
        t->kind = TypeKind::Nil;
        t->name = "NIL";
        return ConstValue{t, llvm::ConstantPointerNull::get(ptrTy())};
    }

    if (auto* de = dynamic_cast<const DesignatorExpr*>(&e); de && de->args)
        return foldBuiltin(*de);
    if (auto* de = dynamic_cast<const DesignatorExpr*>(&e)) {
        if (!de->desig->selectors.empty())
            return std::nullopt;
        // A qualified name is an imported module's constant (key
        // "FileDir_ExTabSize"); otherwise it is a record field (r.x) or the
        // like, never the unqualified constant of that name.
        Symbol* sym = nullptr;
        if (de->desig->module.empty())
            sym = lookupSym(de->desig->ident);
        else if (constModules_->contains(de->desig->module))
            sym = lookupSym(de->desig->module + "_" + de->desig->ident);
        // A procedure is a constant symbol too, but not a constant value.
        if (!sym || !sym->isConst || !sym->type || sym->type->kind == TypeKind::Procedure)
            return std::nullopt;
        // A number, character, BOOLEAN, set, string or NIL; nothing else
        // (such as an address) is a constant value.
        if (llvm::isa_and_nonnull<llvm::ConstantInt, llvm::ConstantFP>(sym->llvmVal) ||
            (sym->type->kind == TypeKind::String &&
             llvm::isa_and_nonnull<llvm::GlobalVariable>(sym->llvmVal)) ||
            (sym->type->kind == TypeKind::Nil &&
             llvm::isa_and_nonnull<llvm::ConstantPointerNull>(sym->llvmVal)))
            return ConstValue{sym->type, llvm::cast<llvm::Constant>(sym->llvmVal)};
        return std::nullopt;
    }

    if (auto* se = dynamic_cast<const SetExpr*>(&e)) {
        uint64_t bits = 0;
        for (auto& elem : se->elements) {
            auto lo = foldConst(*elem.lo);
            auto hi = elem.hi ? foldConst(*elem.hi) : lo;
            if (!lo || !hi || kindOf(*lo) != TypeKind::Integer || kindOf(*hi) != TypeKind::Integer)
                return std::nullopt;
            // Elements outside 0..setBits-1 are left out, as at run time.
            for (int64_t v = std::max<int64_t>(intOf(*lo), 0);
                 v <= std::min<int64_t>(intOf(*hi), setBits - 1); ++v)
                bits |= uint64_t(1) << v;
        }
        return set(bits);
    }

    if (auto* ue = dynamic_cast<const UnaryExpr*>(&e)) {
        auto x = foldConst(*ue->operand);
        if (!x)
            return std::nullopt;
        switch (ue->op) {
        case UnaryOp::Plus:
            if (kindOf(*x) == TypeKind::Integer || kindOf(*x) == TypeKind::Real)
                return x;
            return std::nullopt;
        case UnaryOp::Minus:
            if (kindOf(*x) == TypeKind::Integer)
                return integer(wrap(0 - static_cast<uint64_t>(intOf(*x))));
            if (kindOf(*x) == TypeKind::Real)
                return real(-realOf(*x));
            if (kindOf(*x) == TypeKind::Set)
                return set(~bitsOf(*x));
            return std::nullopt;
        case UnaryOp::Not:
            if (kindOf(*x) == TypeKind::Boolean)
                return boolean(!bitsOf(*x));
            return std::nullopt;
        }
        return std::nullopt;
    }

    auto* be = dynamic_cast<const BinaryExpr*>(&e);
    if (!be)
        return std::nullopt;
    auto l = foldConst(*be->left);
    auto r = foldConst(*be->right);
    if (!l || !r)
        return std::nullopt;
    if (be->op == BinaryOp::In) {
        if (kindOf(*l) != TypeKind::Integer || kindOf(*r) != TypeKind::Set)
            return std::nullopt;
        int64_t v = intOf(*l);
        return boolean(v >= 0 && v < static_cast<int64_t>(setBits) && (bitsOf(*r) >> v & 1));
    }
    // A comparison of two values of an ordered kind.
    auto compare = [&](auto a, auto b) -> std::optional<ConstValue> {
        switch (be->op) {
        case BinaryOp::Eq:
            return boolean(a == b);
        case BinaryOp::Neq:
            return boolean(a != b);
        case BinaryOp::Lt:
            return boolean(a < b);
        case BinaryOp::Leq:
            return boolean(a <= b);
        case BinaryOp::Gt:
            return boolean(a > b);
        case BinaryOp::Geq:
            return boolean(a >= b);
        default:
            return std::nullopt;
        }
    };
    // The characters of a string constant, without its 0X; a CHAR is a
    // one-character string when compared with a string.
    auto stringOf = [](const ConstValue& c) -> std::string {
        if (c.type->kind == TypeKind::Char) {
            auto ch = static_cast<char>(llvm::cast<llvm::ConstantInt>(c.value)->getZExtValue());
            return ch == '\0' ? std::string() : std::string(1, ch); // 0X is ""
        }
        auto* init = llvm::cast<llvm::GlobalVariable>(c.value)->getInitializer();
        if (auto* cds = llvm::dyn_cast<llvm::ConstantDataSequential>(init))
            return cds->getAsCString().str();
        return ""; // "": all zero
    };
    auto isString = [&](const ConstValue& c) { return kindOf(c) == TypeKind::String; };
    if ((isString(*l) && (isString(*r) || kindOf(*r) == TypeKind::Char)) ||
        (isString(*r) && kindOf(*l) == TypeKind::Char))
        return compare(stringOf(*l), stringOf(*r));
    if (kindOf(*l) != kindOf(*r))
        return std::nullopt;
    switch (kindOf(*l)) {
    case TypeKind::Integer: {
        int64_t a = intOf(*l), b = intOf(*r);
        auto ua = static_cast<uint64_t>(a), ub = static_cast<uint64_t>(b);
        switch (be->op) {
        case BinaryOp::Add:
            return integer(wrap(ua + ub));
        case BinaryOp::Sub:
            return integer(wrap(ua - ub));
        case BinaryOp::Mul:
            return integer(wrap(ua * ub));
        case BinaryOp::IDiv:
        case BinaryOp::IMod: {
            // Floor division, as at run time: -7 DIV 2 = -4, -7 MOD 2 = 1.
            if (b == 0)
                error("constant division by zero");
            if (b == -1) // the most negative value wraps to itself; no remainder
                return integer(be->op == BinaryOp::IDiv ? wrap(0 - ua) : 0);
            int64_t q = a / b, m = a % b;
            if (m != 0 && ((m < 0) != (b < 0))) {
                --q;
                m += b;
            }
            return integer(be->op == BinaryOp::IDiv ? q : m);
        }
        default:
            return compare(a, b);
        }
    }
    case TypeKind::Real: {
        double a = realOf(*l), b = realOf(*r);
        switch (be->op) {
        case BinaryOp::Neq: // ordered, as at run time: FALSE if either is a NaN
            return boolean(a < b || a > b);
        case BinaryOp::Add:
            return real(a + b);
        case BinaryOp::Sub:
            return real(a - b);
        case BinaryOp::Mul:
            return real(a * b);
        case BinaryOp::Div:
            return real(a / b);
        default:
            return compare(a, b);
        }
    }
    case TypeKind::Set: {
        uint64_t a = bitsOf(*l), b = bitsOf(*r);
        switch (be->op) {
        case BinaryOp::Add:
            return set(a | b);
        case BinaryOp::Sub:
            return set(a & ~b);
        case BinaryOp::Mul:
            return set(a & b);
        case BinaryOp::Div:
            return set(a ^ b);
        case BinaryOp::Eq:
            return boolean(a == b);
        case BinaryOp::Neq:
            return boolean(a != b);
        case BinaryOp::Leq: // a is a subset of b
            return boolean((a & ~b) == 0);
        case BinaryOp::Geq: // a is a superset of b
            return boolean((b & ~a) == 0);
        default:
            return std::nullopt;
        }
    }
    case TypeKind::Boolean: {
        bool a = bitsOf(*l), b = bitsOf(*r);
        switch (be->op) {
        case BinaryOp::And:
            return boolean(a && b);
        case BinaryOp::Or:
            return boolean(a || b);
        case BinaryOp::Eq:
            return boolean(a == b);
        case BinaryOp::Neq:
            return boolean(a != b);
        default:
            return std::nullopt;
        }
    }
    case TypeKind::Char:
        return compare(bitsOf(*l), bitsOf(*r));
    default:
        return std::nullopt;
    }
}

// A built-in function of constant arguments: ABS, ODD, ORD, CHR, FLT,
// FLOOR, LSL, ASR and ROR, folded as at run time; also LEN of an array of
// fixed length. nullopt for anything else,
// including a wrong argument count (reported when the call is generated).
std::optional<CodeGen::ConstValue> CodeGen::foldBuiltin(const DesignatorExpr& de) {
    const Designator& d = *de.desig;
    if (!d.selectors.empty())
        return std::nullopt;
    // SYSTEM.SIZE(T): the size of type T in bytes.
    if (!sysAlias_.empty() && d.module == sysAlias_ && d.ident == "SIZE" && de.args->size() == 1) {
        OberonTypePtr t = tryGetTypeArg(*de.args->front());
        if (!t)
            return std::nullopt;
        llvm::DataLayout DL(llvmMod_.get());
        return ConstValue{typeTable_["INTEGER"],
                          intConst(static_cast<int64_t>(DL.getTypeAllocSize(toLLVM(t))))};
    }
    if (!refersToUniverse(d))
        return std::nullopt;
    // LEN of an array of fixed length is that length; of an open array, it
    // is known only at run time. The array's type is looked up in this
    // module, so an imported module's LEN constant is left out.
    if (d.ident == "LEN" && de.args->size() == 1) {
        if (constModules_ != &importedModules_)
            return std::nullopt;
        auto* a = dynamic_cast<const DesignatorExpr*>(de.args->front().get());
        if (!a || a->args)
            return std::nullopt;
        auto t = typeOfDesig(*a->desig);
        if (!t || t->kind != TypeKind::Array || t->isOpen)
            return std::nullopt;
        return ConstValue{typeTable_["INTEGER"], intConst(t->length)};
    }
    std::vector<ConstValue> args;
    for (auto& a : *de.args) {
        auto c = foldConst(*a);
        if (!c)
            return std::nullopt;
        args.push_back(*c);
    }
    auto kind = [&](std::size_t i) { return args[i].type->kind; };
    auto intOf = [&](std::size_t i) {
        return llvm::cast<llvm::ConstantInt>(args[i].value)->getSExtValue();
    };
    auto bitsOf = [&](std::size_t i) {
        return llvm::cast<llvm::ConstantInt>(args[i].value)->getZExtValue();
    };
    auto realOf = [&](std::size_t i) {
        llvm::APFloat v = llvm::cast<llvm::ConstantFP>(args[i].value)->getValueAPF();
        bool lost = false;
        v.convert(llvm::APFloat::IEEEdouble(), llvm::APFloat::rmNearestTiesToEven, &lost);
        return v.convertToDouble();
    };
    auto integer = [&](int64_t v) { return ConstValue{typeTable_["INTEGER"], intConst(v)}; };
    auto real = [&](double v) {
        return ConstValue{typeTable_["REAL"], llvm::ConstantFP::get(realTy(), v)};
    };
    const std::string& name = d.ident;
    if (args.size() == 1) {
        if (name == "ABS" && kind(0) == TypeKind::Integer)
            return integer(intOf(0) < 0 ? static_cast<int64_t>(0 - static_cast<uint64_t>(intOf(0)))
                                        : intOf(0));
        if (name == "ABS" && kind(0) == TypeKind::Real)
            return real(std::fabs(realOf(0)));
        if (name == "ODD" && kind(0) == TypeKind::Integer)
            return ConstValue{typeTable_["BOOLEAN"],
                              llvm::ConstantInt::getBool(ctx_, (bitsOf(0) & 1) != 0)};
        if (name == "ORD" && (kind(0) == TypeKind::Char || kind(0) == TypeKind::Boolean ||
                              kind(0) == TypeKind::Set || kind(0) == TypeKind::Integer))
            return integer(static_cast<int64_t>(bitsOf(0)));
        if (name == "ORD" && kind(0) == TypeKind::Real) // the REAL's bit pattern
            return ConstValue{
                typeTable_["INTEGER"],
                llvm::ConstantInt::get(intTy(), llvm::cast<llvm::ConstantFP>(args[0].value)
                                                    ->getValueAPF()
                                                    .bitcastToAPInt()
                                                    .sextOrTrunc(intTy()->getBitWidth()))};
        if (name == "ORD" && kind(0) == TypeKind::Nil)
            return integer(0);
        if (name == "CHR" && kind(0) == TypeKind::Integer)
            return ConstValue{
                typeTable_["CHAR"],
                llvm::ConstantInt::get(llvm::Type::getInt8Ty(ctx_), bitsOf(0) & 0xFF)};
        if (name == "FLT" && kind(0) == TypeKind::Integer)
            return real(static_cast<double>(intOf(0)));
        if (name == "FLOOR" && kind(0) == TypeKind::Real)
            return integer(static_cast<int64_t>(std::floor(realOf(0))));
        return std::nullopt;
    }
    if (args.size() == 2 && kind(0) == TypeKind::Integer && kind(1) == TypeKind::Integer &&
        (name == "LSL" || name == "ASR" || name == "ROR")) {
        // On a full INTEGER word, the count taken modulo the word size.
        unsigned W = intTy()->getBitWidth();
        uint64_t mask = W >= 64 ? ~uint64_t(0) : (uint64_t(1) << W) - 1;
        auto n = static_cast<unsigned>(bitsOf(1) % W);
        uint64_t x = static_cast<uint64_t>(intOf(0)) & mask;
        if (name == "LSL")
            return integer(static_cast<int64_t>(x << n));
        if (name == "ASR")
            return integer(intOf(0) >> n); // intOf is sign-extended from W bits
        return integer(static_cast<int64_t>(n == 0 ? x : (x >> n | x << (W - n))));
    }
    return std::nullopt;
}

int64_t CodeGen::evalConstInt(const Expr& e) {
    if (auto* il = dynamic_cast<const IntLitExpr*>(&e))
        return parseIntLit(il->raw);

    if (auto* ue = dynamic_cast<const UnaryExpr*>(&e)) {
        if (ue->op == UnaryOp::Minus)
            return -evalConstInt(*ue->operand);
        if (ue->op == UnaryOp::Plus)
            return evalConstInt(*ue->operand);
    }

    if (auto* be = dynamic_cast<const BinaryExpr*>(&e)) {
        int64_t lv = evalConstInt(*be->left);
        int64_t rv = evalConstInt(*be->right);
        switch (be->op) {
        case BinaryOp::Add:
            return lv + rv;
        case BinaryOp::Sub:
            return lv - rv;
        case BinaryOp::Mul:
            return lv * rv;
        case BinaryOp::IDiv:
        case BinaryOp::IMod: {
            // Floor division, as at run time: -7 DIV 2 = -4, -7 MOD 2 = 1.
            if (rv == 0)
                error("constant division by zero");
            int64_t q = lv / rv, r = lv % rv;
            if (r != 0 && ((r < 0) != (rv < 0))) {
                --q;
                r += rv;
            }
            return be->op == BinaryOp::IDiv ? q : r;
        }
        default:
            break;
        }
    }

    if (auto* de = dynamic_cast<const DesignatorExpr*>(&e)) {
        if (!de->args && de->desig->selectors.empty()) {
            // Try module-qualified key first (e.g. "FileDir_ExTabSize")
            Symbol* sym = nullptr;
            if (!de->desig->module.empty())
                sym = lookupSym(de->desig->module + "_" + de->desig->ident);
            if (!sym)
                sym = lookupSym(de->desig->ident);
            if (sym && sym->isConst && sym->llvmVal) {
                if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(sym->llvmVal))
                    return static_cast<int64_t>(ci->getSExtValue());
            }
        }
    }

    error("array length is not a constant integer expression");
}
