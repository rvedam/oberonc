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
#if __has_include(<llvm/TargetParser/Host.h>) // LLVM 17+
#include <llvm/TargetParser/Host.h>
#else
#include <llvm/Support/Host.h>
#endif
#include <llvm/Support/TargetSelect.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/IR/DataLayout.h>

#include <cassert>
#include <fstream>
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
#if __has_include(<llvm/TargetParser/Host.h>) // LLVM 17+
    auto rm = std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_);
#else // LLVM 14
    auto rm = llvm::Optional<llvm::Reloc::Model>(llvm::Reloc::PIC_);
#endif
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
#if __has_include(<llvm/TargetParser/Host.h>) // LLVM 17+
    if (tm_->addPassesToEmitFile(pm, dest, nullptr, llvm::CodeGenFileType::ObjectFile))
#else // LLVM 14
    if (tm_->addPassesToEmitFile(pm, dest, nullptr, llvm::CGFT_ObjectFile))
#endif
        throw std::runtime_error("LLVM cannot emit object file for this target");

    pm.run(*llvmMod_);
    dest.flush();
}

// -----------------------------------------------------------------------
// Symbol-table helpers
// -----------------------------------------------------------------------
CodeGen::Symbol* CodeGen::lookupSym(const std::string& name) {
    for (int i = static_cast<int>(scopes_.size()) - 1; i >= 0; --i) {
        auto it = scopes_[i].find(name);
        if (it != scopes_[i].end())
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
    // Pointer → pointer bitcast
    if (v->getType()->isPointerTy() && tgt->isPointerTy())
        return b_->CreateBitCast(v, tgt);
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
    return llvm::PointerType::get(llvm::Type::getInt8Ty(ctx_), 0);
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
        out.push_back(f.byRef ? llvm::PointerType::get(lt, 0) : lt);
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
            for (int i = static_cast<int>(a->lengths.size()) - 2; i >= 0; --i) {
                auto outer = std::make_shared<OberonType>();
                outer->kind = TypeKind::Array;
                outer->length = evalConstInt(*a->lengths[static_cast<size_t>(i)]);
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
            for (auto& sec : pt->params->sections)
                for (auto& pn : sec.names) {
                    ProcParam pp;
                    pp.isVar = sec.isVar;
                    pp.name = pn;
                    pp.type = resolveType(*sec.formalType);
                    t->params.push_back(std::move(pp));
                }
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
        result = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx_), 0);
        break;
    case TypeKind::Array:
        if (t->isOpen)
            // Open arrays passed as raw element pointer
            result = llvm::PointerType::get(toLLVM(t->elem), 0);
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
        std::vector<llvm::Type*> fieldTypes;
        for (auto& f : t->fields)
            fieldTypes.push_back(toLLVM(f.type));
        result = llvm::StructType::get(ctx_, fieldTypes);
        break;
    }
    case TypeKind::Pointer:
        if (t->ptrBase)
            result = llvm::PointerType::get(toLLVM(t->ptrBase), 0);
        else
            result = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx_), 0);
        break;
    case TypeKind::Procedure:
        result = llvm::PointerType::get(toLLVMFunctionType(t), 0);
        break;
    }
    if (result)
        llvmTypeCache_[t.get()] = result;
    return result;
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
                std::vector<llvm::Type*> fts;
                for (auto& f : ot->fields)
                    fts.push_back(toLLVM(f.type));
                st->setBody(fts);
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
                // Update LLVM type cache for this pointer
                llvmTypeCache_[ot.get()] = llvm::PointerType::get(toLLVM(ot->ptrBase), 0);
            }
        }
    }
}

// -----------------------------------------------------------------------
// Import declarations
// Declares external C functions matching the runtime library.
// -----------------------------------------------------------------------
void CodeGen::genImports(const std::vector<ImportEntry>& imports) {
    auto* voidTy = llvm::Type::getVoidTy(ctx_);
    auto* i8Ptr = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx_), 0);
    auto* i64 = llvm::Type::getInt64Ty(ctx_);
    auto* i64Ptr = llvm::PointerType::get(i64, 0);
    auto* dbl = llvm::Type::getDoubleTy(ctx_);

    // Always declare Oberon_NEW (used by the NEW() built-in)
    {
        auto* ft = llvm::FunctionType::get(i8Ptr, {i64}, false);
        extFuncs_["Oberon_NEW"] = llvm::Function::Create(ft, llvm::Function::ExternalLinkage,
                                                         "Oberon_NEW", llvmMod_.get());
    }
    // Always declare Oberon_Trap (used by ASSERT built-in)
    {
        auto* ft = llvm::FunctionType::get(voidTy, {}, false);
        extFuncs_["Oberon_Trap"] = llvm::Function::Create(ft, llvm::Function::ExternalLinkage,
                                                          "Oberon_Trap", llvmMod_.get());
    }

    for (auto& imp : imports) {
        std::string modAlias = imp.alias.empty() ? imp.name : imp.alias;
        importedModules_.insert(modAlias);
        std::string mod = imp.name;

        if (mod == "Out") {
            auto decl = [&](const char* fn, llvm::FunctionType* ft) {
                auto* f =
                    llvm::Function::Create(ft, llvm::Function::ExternalLinkage, fn, llvmMod_.get());
                extFuncs_[std::string(fn)] = f;
            };
            decl("Out_String", llvm::FunctionType::get(voidTy, {i8Ptr}, false));
            decl("Out_Ln", llvm::FunctionType::get(voidTy, {}, false));
            decl("Out_Int", llvm::FunctionType::get(voidTy, {i64, i64}, false));
            decl("Out_Real", llvm::FunctionType::get(voidTy, {dbl, i64}, false));
            decl("Out_Char", llvm::FunctionType::get(voidTy, {llvm::Type::getInt8Ty(ctx_)}, false));
        } else if (mod == "In") {
            auto decl = [&](const char* fn, llvm::FunctionType* ft) {
                extFuncs_[std::string(fn)] =
                    llvm::Function::Create(ft, llvm::Function::ExternalLinkage, fn, llvmMod_.get());
            };
            decl("In_Int", llvm::FunctionType::get(voidTy, {i64Ptr}, false));
            decl("In_Real",
                 llvm::FunctionType::get(voidTy, {llvm::PointerType::get(dbl, 0)}, false));
            decl("In_Char",
                 llvm::FunctionType::get(
                     voidTy, {llvm::PointerType::get(llvm::Type::getInt8Ty(ctx_), 0)}, false));
            // With --int32, INTEGER and REAL variables are narrower than the
            // runtime's int64_t*/double* parameters: call through private
            // wrappers that read into a full-width temporary and narrow it.
            if (int32_) {
                auto wrap = [&](const char* name, llvm::Type* wide, llvm::Type* narrow) {
                    llvm::Function* rt = extFuncs_[name];
                    auto* fn = llvm::Function::Create(
                        llvm::FunctionType::get(voidTy, {llvm::PointerType::get(narrow, 0)}, false),
                        llvm::Function::InternalLinkage, std::string(name) + "_narrow",
                        llvmMod_.get());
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
            for (auto& h : halFns) {
                std::vector<llvm::Type*> ps(h.nargs, i64);
                auto* ft = llvm::FunctionType::get(h.returns ? i64 : voidTy, ps, false);
                extFuncs_[h.name] = llvm::Function::Create(ft, llvm::Function::ExternalLinkage,
                                                           h.name, llvmMod_.get());
            }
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

    loadedUserModules_.push_back({alias, modName});

    // Parse the module to extract exported procedure signatures
    Module importedMod;
    try {
        Lexer lex(source, modName + ".Mod");
        Parser parser(lex);
        importedMod = parser.parseModule();
    } catch (...) {
        return; // parse failure → skip
    }

    // Recursively load this module's own imports before processing its types.
    // This ensures transitively-needed types (e.g. Files.Rider used in Texts'
    // Reader record) are in typeTable_ when resolveType runs below.
    for (auto& imp : importedMod.imports) {
        if (imp.name == "SYSTEM" || imp.name == "Out" || imp.name == "In")
            continue;
        // Skip if already loaded (prevents infinite recursion and duplicate work).
        bool already = false;
        for (auto& [a, m] : loadedUserModules_)
            if (m == imp.name) {
                already = true;
                break;
            }
        if (!already)
            loadModuleInterface(imp.name, imp.name);
        // Don't add to importedModules_: the current (top-level) module didn't
        // explicitly import this transitive dependency.
    }

    // Import exported constants as compile-time values in the symbol table.
    std::vector<std::string> importTempConstKeys;
    for (auto& cd : importedMod.decls.consts) {
        if (!cd.exported)
            continue;
        std::string symKey = alias + "_" + cd.name;
        if (lookupSym(symKey))
            continue;
        try {
            int64_t val = evalConstInt(*cd.value);
            Symbol sym;
            sym.isConst = true;
            sym.type = typeTable_["INTEGER"];
            sym.llvmVal = intConst(val);
            addSym(symKey, sym); // copy; we also register the short name below
            // Register under the short name so that Pass 2 resolveType/evalConstInt
            // can resolve unqualified references (e.g. "FnLength" in the expression
            // "ARRAY FnLength OF CHAR" appearing inside the imported module's source).
            if (!lookupSym(cd.name)) {
                addSym(cd.name, std::move(sym));
                importTempConstKeys.push_back(cd.name);
            }
        } catch (...) { /* skip non-integer-foldable constants */
        }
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
                    std::vector<llvm::Type*> elts;
                    for (auto& [fn, ft] : filled->fields)
                        elts.push_back(toLLVM(ft));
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
                if (stub->ptrBase)
                    llvmTypeCache_[stub.get()] = llvm::PointerType::get(toLLVM(stub->ptrBase), 0);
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
            llvmTypeCache_[ot.get()] = llvm::PointerType::get(toLLVM(ot->ptrBase), 0);
        }
    }
}

// -----------------------------------------------------------------------
// Constant declarations
// -----------------------------------------------------------------------
void CodeGen::genConstDecls(const std::vector<ConstDecl>& decls, bool global) {
    for (auto& cd : decls) {
        Symbol sym;
        sym.isConst = true;
        if (auto* s = dynamic_cast<const StringLitExpr*>(cd.value.get())) {
            std::string content = parseStrContent(s->raw);
            bool isHexChar = !s->raw.empty() && s->raw.back() == 'X';
            bool isCharLit = isHexChar || content.size() == 1;
            if (isCharLit) {
                // Single-char or hex char constant: register as CHAR (i8), not String (ptr).
                unsigned char cv = content.empty() ? '\0' : static_cast<unsigned char>(content[0]);
                sym.type = typeTable_["CHAR"];
                sym.llvmVal = llvm::ConstantInt::get(llvm::Type::getInt8Ty(ctx_), cv);
            } else {
                auto* gv = getOrCreateStrLit(content);
                auto t = std::make_shared<OberonType>();
                t->kind = TypeKind::String;
                t->name = "STRING";
                sym.type = t;
                sym.llvmVal = gv;
            }
        } else if (auto* i = dynamic_cast<const IntLitExpr*>(cd.value.get())) {
            sym.type = typeTable_["INTEGER"];
            sym.llvmVal = intConst(parseIntLit(i->raw));
        } else if (auto* r = dynamic_cast<const RealLitExpr*>(cd.value.get())) {
            sym.type = typeTable_["REAL"];
            sym.llvmVal = llvm::ConstantFP::get(realTy(), parseRealLit(r->raw));
        } else if (dynamic_cast<const TrueExpr*>(cd.value.get())) {
            sym.type = typeTable_["BOOLEAN"];
            sym.llvmVal = llvm::ConstantInt::getTrue(ctx_);
        } else if (dynamic_cast<const FalseExpr*>(cd.value.get())) {
            sym.type = typeTable_["BOOLEAN"];
            sym.llvmVal = llvm::ConstantInt::getFalse(ctx_);
        } else {
            // Try to fold as a compile-time integer constant first.
            // This handles negatives (-64), hex constants, arithmetic, etc.
            try {
                int64_t val = evalConstInt(*cd.value);
                sym.type = typeTable_["INTEGER"];
                sym.llvmVal = intConst(val);
            } catch (const std::runtime_error&) {
                // Not a constant integer: can only generate in a function context.
                if (!global) {
                    sym.type = typeTable_["INTEGER"]; // best guess
                    sym.llvmVal = genExpr(*cd.value);
                }
            }
        }
        if (sym.llvmVal)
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
    genConstDecls(pd.consts, /*global=*/false);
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
    genConstDecls(ds.consts, global); // must precede type/var resolution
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

    // Create [N+1 x i8] null-terminated constant
    auto* arrTy = llvm::ArrayType::get(llvm::Type::getInt8Ty(ctx_), content.size() + 1);
    std::vector<llvm::Constant*> chars;
    for (unsigned char c : content)
        chars.push_back(llvm::ConstantInt::get(llvm::Type::getInt8Ty(ctx_), c));
    chars.push_back(llvm::ConstantInt::get(llvm::Type::getInt8Ty(ctx_), 0));
    auto* init = llvm::ConstantArray::get(arrTy, chars);
    auto* gv = new llvm::GlobalVariable(*llvmMod_, arrTy, true, llvm::GlobalValue::PrivateLinkage,
                                        init, ".str");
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
