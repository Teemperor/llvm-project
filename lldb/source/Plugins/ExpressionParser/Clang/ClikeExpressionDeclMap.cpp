//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "ClangTypeConverter.h"

#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Mangled.h"
#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Expression/DiagnosticManager.h"
#include "lldb/Expression/Expression.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/ObjectFile.h"
#include "lldb/Symbol/Symbol.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Symbol/VariableList.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/RegisterContext.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"
#include "lldb/ValueObject/ValueObjectVariable.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclarationName.h"
#include "clang/Sema/ExternalSemaSource.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/FormatVariadic.h"

using namespace lldb_private;
using namespace lldb;

/// clang::ExternalSemaSource proxy that forwards to a ClikeExpressionDeclMap.
/// Mirrors ClangASTSource's proxy: the parser's ASTContext owns the source, so
/// the state-holding decl map is kept separate.
namespace {
class ClikeASTSourceProxy : public clang::ExternalSemaSource {
public:
  explicit ClikeASTSourceProxy(ClikeExpressionDeclMap &map) : m_map(map) {}

  bool FindExternalVisibleDeclsByName(
      const clang::DeclContext *dc, clang::DeclarationName name,
      const clang::DeclContext *original_dc) override {
    llvm::SmallVector<clang::NamedDecl *, 4> decls;
    m_map.FindExternalVisibleDecls(dc, name, decls);
    if (decls.empty()) {
      // Don't cache a negative result produced while we were mid-generation:
      // the global-function search is skipped then (it would just be
      // reconciling names of decls we are synthesizing), so caching "no decls"
      // could hide a function that the expression genuinely references later.
      if (!m_map.IsGeneratingDecls())
        SetNoExternalVisibleDeclsForName(dc, name);
      return false;
    }
    SetExternalVisibleDeclsForName(dc, name, decls);
    return true;
  }

  void CompleteType(clang::TagDecl *tag_decl) override {
    m_map.CompleteType(tag_decl);
  }

  bool layoutRecordType(
      const clang::RecordDecl *record, uint64_t &size, uint64_t &alignment,
      llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &base_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &vbase_offsets) override {
    return m_map.LayoutRecordType(record, size, alignment, field_offsets,
                                  base_offsets, vbase_offsets);
  }

  void StartTranslationUnit(clang::ASTConsumer *) override {
    m_map.StartTranslationUnit();
  }

private:
  ClikeExpressionDeclMap &m_map;
};
} // namespace

ClikeExpressionDeclMap::ClikeExpressionDeclMap(
    bool keep_result_in_memory,
    Materializer::PersistentVariableDelegate *result_delegate,
    const lldb::TargetSP &target)
    : m_target(target), m_result_delegate(result_delegate),
      m_keep_result_in_memory(keep_result_in_memory) {}

ClikeExpressionDeclMap::~ClikeExpressionDeclMap() {
  // The parser ID is this object's address, so parser vars left behind on the
  // (target-owned) persistent variables would be picked up by a later decl
  // map that happens to be allocated at the same address.
  DidParse();
}

ClangASTGenerator &ClikeExpressionDeclMap::GetGenerator() {
  assert(m_ast_context && "parser AST context not installed yet");
  if (!m_generator) {
    m_generator.emplace(*m_ast_context);
    // Let the generator resolve a type that is only forward-declared in the
    // module it was parsed from but fully defined in another module of the
    // target (TypeSystemClike has no cross-module ASTImporter).
    m_generator->SetTarget(m_target);
  }
  return *m_generator;
}

void ClikeExpressionDeclMap::InstallASTContext(clang::ASTContext &ast) {
  m_ast_context = &ast;
}

/// The scratch TypeSystemClike that owns result/persistent types.
static TypeSystemClike *GetScratchClike(Target *target) {
  if (!target)
    return nullptr;
  auto ts_or_err =
      target->GetScratchTypeSystemForLanguage(eLanguageTypeC_plus_plus);
  if (!ts_or_err) {
    llvm::consumeError(ts_or_err.takeError());
    return nullptr;
  }
  return llvm::dyn_cast_or_null<TypeSystemClike>(ts_or_err->get());
}

bool ClikeExpressionDeclMap::WillParse(ExecutionContext &exe_ctx,
                                       Materializer *materializer) {
  m_exe_ctx = exe_ctx;
  m_materializer = materializer;

  Target *target = exe_ctx.GetTargetPtr();
  if (target) {
    m_persistent_vars =
        target->GetPersistentExpressionStateForLanguage(eLanguageTypeC);
    Process *process = exe_ctx.GetProcessPtr();
    if (process) {
      m_byte_order = process->GetByteOrder();
      m_addr_byte_size = process->GetAddressByteSize();
    } else {
      m_byte_order = target->GetArchitecture().GetByteOrder();
      m_addr_byte_size = target->GetArchitecture().GetAddressByteSize();
    }
  }
  return true;
}

void ClikeExpressionDeclMap::DidParse() {
  for (size_t i = 0, e = m_found_entities.GetSize(); i != e; ++i) {
    if (ExpressionVariableSP var_sp = m_found_entities.GetVariableAtIndex(i))
      llvm::cast<ClangExpressionVariable>(var_sp.get())
          ->DisableParserVars(GetParserID());
  }
  if (!m_persistent_vars)
    return;
  for (size_t i = 0, e = m_persistent_vars->GetSize(); i != e; ++i) {
    if (auto *pvar = llvm::dyn_cast_or_null<ClangExpressionVariable>(
            m_persistent_vars->GetVariableAtIndex(i).get()))
      pvar->DisableParserVars(GetParserID());
  }
}

void ClikeExpressionDeclMap::InstallCodeGenerator(
    clang::ASTConsumer *code_gen) {
  m_code_gen = code_gen;
}

void ClikeExpressionDeclMap::InstallDiagnosticManager(
    DiagnosticManager &diag_manager) {
  m_diagnostics = &diag_manager;
}

llvm::IntrusiveRefCntPtr<clang::ExternalASTSource>
ClikeExpressionDeclMap::CreateProxy() {
  return llvm::makeIntrusiveRefCnt<ClikeASTSourceProxy>(*this);
}

CompilerType ClikeExpressionDeclMap::WrapType(clang::QualType qt) {
  if (qt.isNull())
    return {};
  TypeSystemClike *scratch = GetScratchClike(m_exe_ctx.GetTargetPtr());
  if (!scratch)
    return {};
  return ClangTypeConverter(GetGenerator(), *scratch).Convert(qt);
}

void ClikeExpressionDeclMap::StartTranslationUnit() {
  if (!m_ast_context)
    return;
  m_ast_context->getTranslationUnitDecl()->setHasExternalVisibleStorage();
  m_ast_context->getTranslationUnitDecl()->setHasExternalLexicalStorage();
}

clang::NamedDecl *ClikeExpressionDeclMap::CreateLocalVarsNamespace(
    const clang::DeclContext *dc,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  clang::ASTContext &ast = *m_ast_context;
  auto *tu = ast.getTranslationUnitDecl();
  auto *nsd = clang::NamespaceDecl::Create(
      ast, tu, /*Inline=*/false, clang::SourceLocation(),
      clang::SourceLocation(), &ast.Idents.get("$__lldb_local_vars"),
      /*PrevDecl=*/nullptr, /*Nested=*/false);
  // Members (the local variables) are provided on demand.
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  decls.push_back(nsd);
  return nsd;
}

void ClikeExpressionDeclMap::CompleteType(clang::TagDecl *tag_decl) {
  if (m_ast_context)
    GetGenerator().CompleteRecord(tag_decl);
}

bool ClikeExpressionDeclMap::LayoutRecordType(
    const clang::RecordDecl *record, uint64_t &size, uint64_t &alignment,
    llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
    llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
        &base_offsets,
    llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
        &vbase_offsets) {
  if (!m_ast_context)
    return false;
  return GetGenerator().LayoutRecord(record, size, alignment, field_offsets,
                                     base_offsets, vbase_offsets);
}

bool ClikeExpressionDeclMap::FindExternalVisibleDecls(
    const clang::DeclContext *dc, clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (!m_ast_context)
    return false;

  clang::IdentifierInfo *ii = name.getAsIdentifierInfo();
  if (!ii)
    return false;
  llvm::StringRef sname = ii->getName();

  if (const auto *nsd = llvm::dyn_cast<clang::NamespaceDecl>(dc)) {
    if (nsd->getName() == "$__lldb_local_vars")
      return LookupLocalVariable(dc, ConstString(sname), decls);
    return false;
  }

  if (llvm::isa<clang::TranslationUnitDecl>(dc))
    return FindVisibleDeclsInTranslationUnit(dc, sname, decls);
  return false;
}

bool ClikeExpressionDeclMap::FindVisibleDeclsInTranslationUnit(
    const clang::DeclContext *dc, llvm::StringRef sname,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (sname == "$__lldb_local_vars") {
    CreateLocalVarsNamespace(dc, decls);
    return !decls.empty();
  }
  // A persistent expression variable ($0, $1, $foo, ...) referenced by the
  // expression, but not one of the internal $__lldb_* names.
  if (sname.starts_with("$") && !sname.starts_with("$__lldb")) {
    if (LookupPersistentVariable(dc, ConstString(sname), decls))
      return true;
    // Skip the persistent-type lookup while we are synthesizing decls:
    // placing a persistent type's decl into the (external-visible) TU makes
    // clang reconcile that name here too, but that is an internal
    // reconciliation lookup for the very name we are currently generating,
    // not a reference from the expression -- servicing it would call back
    // into GetGenerator().Generate() for the same type and recurse without
    // end (e.g. a nested persistent type whose field references another
    // persistent type, or simply a name being generated referencing
    // itself). A genuine reference to the name resolves once the parser
    // itself asks (outside generation).
    if (IsGeneratingDecls())
      return false;
    // Not a persistent variable: maybe it's a persistent TYPE (`struct
    // $foo`, a persistent typedef `$bar`) declared by an earlier
    // expression.
    if (LookupPersistentType(dc, ConstString(sname), decls))
      return true;
    // Not a persistent variable or type: fall back to treating it as a
    // register name (e.g. `$arg1`, `$pc`, `$sp`), mirroring
    // ClangExpressionDeclMap.
    return LookupRegister(dc, ConstString(sname), decls);
  }
  // A variable, function or type referenced by the expression (e.g. `x`,
  // `globalFuncCall()` or `myint`).
  if (!sname.starts_with("$")) {
    // m_lookups_enabled is on by default (an ordinary `expr`/`frame
    // variable` must resolve every free name from the start) but is turned
    // off for a self-contained ClangUtilityFunction decl map (see
    // ClangUtilityFunctionHelper::ResetDeclMap). Those utility functions
    // (e.g. PlatformPOSIX's dlopen/dlsym/dlclose/dlerror wrapper) are
    // plain, self-sufficient C programs with no `$`-prefixed marker ever
    // appearing in their text, so this gate simply never opens for them:
    // every name resolves from the function's own text, mirroring the
    // legacy ClangExpressionDeclMap path. Without the gate, Sema probing an
    // ordinary identifier while parsing a declarator (e.g. classifying
    // whether `dlopen` names a type before parsing
    // `extern "C" void *dlopen(const char*, int);`) would synthesize a decl
    // for a name the function's own text is about to declare properly
    // moments later (a symbol-only fallback decl for `dlerror`, say),
    // leaving both visible and making a later matching call ambiguous.
    if (!m_lookups_enabled)
      return false;
    // Skip the whole-module function search while we are synthesizing decls:
    // adding a named decl to the (external-visible) TU makes clang look that
    // name up here, but those are internal reconciliation lookups, not
    // references from the expression. Running a module-wide FindFunctions per
    // such name is what made completing large types (e.g. clang::Sema)
    // effectively never finish. Genuine references are looked up while the
    // parser runs (outside generation) and still resolve.
    if (IsGeneratingDecls())
      return false;
    // A bare name at TU scope can refer to a local variable in the current
    // frame even when local variables are not injected as members of the
    // synthetic `$__lldb_local_vars` namespace (i.e. when the
    // `target.experimental.inject-local-vars` setting is off). This mirrors
    // ClangExpressionDeclMap, which always performs a local-variable lookup
    // for unqualified names before falling back to globals.
    if (LookupLocalVariable(dc, ConstString(sname), decls))
      return true;
    // A name at file scope can refer to a global variable or a function.
    // Prefer the variable (an object shadows a function of the same name in
    // C/C++ unqualified lookup), then fall back to functions.
    bool found = LookupGlobalVariable(dc, ConstString(sname), decls);
    if (!found)
      found = LookupFunctions(dc, ConstString(sname), decls);
    // A single name can denote both an ordinary entity (a variable or
    // function) and a type/namespace of the same name -- e.g. a class `D`
    // and a global `void *D`, or a namespace and a variable. C++ ordinary
    // lookup hides the type behind the variable for a bare reference (`D`),
    // but a nested-name-specifier (`D::i`) or an elaborated type still finds
    // the class/namespace. Hand clang every candidate so it can pick the
    // right one for the syntactic context. If a variable/function was
    // already found above we still add the type/namespace here rather than
    // returning, so `D::i` resolves the class even though `void *D` shadows
    // it for `D` alone.
    found |= LookupType(dc, ConstString(sname), decls);
    // A persistent type declared by an earlier top-level expression (`expr
    // --top-level -- struct Foo {...};`) is not `$`-prefixed but still only
    // lives in ClangPersistentVariables (there is no debug-info Type for
    // it). Only tried once every debug-info candidate above missed, so a
    // real same-named class/global is never shadowed by a stale persistent
    // one.
    if (!found)
      found = LookupPersistentType(dc, ConstString(sname), decls);
    // Last resort: a call to a code symbol that has no debug info (e.g. a
    // libc function like `strlen`). Only when nothing with debug info
    // matched, so a real function / variable / type / namespace is never
    // shadowed by a bare symbol (which regressed same-named debug-info
    // lookups before). The expression must cast the call to a concrete type.
    if (!found)
      found = LookupSymbolFunction(dc, ConstString(sname), decls);
    // Last resort for a data reference: a global variable that has no debug
    // info, present only as a data symbol (e.g. a hidden global in a stripped
    // translation unit). Only when nothing with debug info matched, so a real
    // variable / function / type is never shadowed by a bare symbol.
    if (!found)
      found = LookupGlobalDataSymbol(dc, ConstString(sname), decls);
    return found;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupLocalVariable(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  StackFrame *frame = m_exe_ctx.GetFramePtr();
  if (!frame)
    return false;

  VariableListSP vars = frame->GetInScopeVariableList(true);
  if (!vars)
    return false;

  for (size_t i = 0, e = vars->GetSize(); i != e; ++i) {
    VariableSP var = vars->GetVariableAtIndex(i);
    if (!var || var->GetName() != name)
      continue;

    Type *var_type = var->GetType();
    if (!var_type)
      return false;
    CompilerType var_clike_type = var_type->GetFullCompilerType();
    if (!var_clike_type)
      return false;

    clang::QualType qt = GetGenerator().Generate(var_clike_type);
    if (qt.isNull()) {
      LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for {0}", name);
      return false;
    }

    // Locals are represented by a reference to their storage (matching the
    // legacy Clang path), unless the variable is itself a reference.
    clang::QualType var_qt =
        qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);

    auto *vd = clang::VarDecl::Create(
        *m_ast_context, const_cast<clang::DeclContext *>(dc),
        clang::SourceLocation(), clang::SourceLocation(),
        name.GetCString() ? &m_ast_context->Idents.get(name.GetStringRef())
                          : nullptr,
        var_qt, nullptr, clang::SC_Static);
    decls.push_back(vd);

    ValueObjectSP valobj = ValueObjectVariable::Create(frame, var);
    auto *entity = new ClangExpressionVariable(valobj);
    m_found_entities.AddNewlyConstructedVariable(entity);
    entity->EnableParserVars(GetParserID());
    ClangExpressionVariable::ParserVars *pv =
        entity->GetParserVars(GetParserID());
    pv->m_named_decl = vd;
    pv->m_llvm_value = nullptr;
    pv->m_lldb_var = var;
    if (var_qt->isReferenceType())
      entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
    return true;
  }

  return false;
}

bool ClikeExpressionDeclMap::LookupFunctions(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  target->GetImages().FindFunctions(
      name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase, options,
      sc_list);

  // A target-wide search can return, alongside a global `::func()`, a
  // file-local `static func()` from another translation unit that has the same
  // signature. In C++ a file-static function in the current translation unit
  // hides the global one, so when the frame's own compile unit declares a
  // matching function, prefer it: order those candidates first so the signature
  // dedup below keeps the frame-CU-local one rather than an arbitrary
  // same-signature duplicate.
  std::vector<SymbolContext> ordered(sc_list.begin(), sc_list.end());
  if (StackFrame *frame = m_exe_ctx.GetFramePtr()) {
    SymbolContext frame_sc =
        frame->GetSymbolContext(lldb::eSymbolContextCompUnit);
    if (CompileUnit *frame_cu = frame_sc.comp_unit)
      std::stable_sort(
          ordered.begin(), ordered.end(),
          [frame_cu](const SymbolContext &a, const SymbolContext &b) {
            return (a.comp_unit == frame_cu) && (b.comp_unit != frame_cu);
          });
  }

  bool added = false;
  // FindFunctions can return the same underlying function more than once (e.g.
  // matched both by base and full name, or once per module), and a name can
  // resolve to several distinct functions that share an identical signature
  // (e.g. a file-local `static` function defined in several translation units).
  // Both cases would synthesize identical-signature FunctionDecls, which clang
  // then reports as an ambiguous call. Genuine overloads differ in signature
  // and must remain distinct, so dedup by the function's type signature.
  llvm::StringSet<> seen_signatures;
  for (const SymbolContext &sc : ordered) {
    Function *function = sc.function;
    if (!function)
      continue;
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    if (!func_clike_type || !func_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    if (!seen_signatures.insert(func_clike_type.GetTypeName().GetStringRef())
             .second)
      continue;

    // Build the asm label the JIT resolves the call through.
    ConstString mangled = function->GetMangled().GetMangledName();
    if (!mangled)
      mangled = function->GetMangled().GetDemangledName();
    lldb::user_id_t module_id =
        sc.module_sp ? sc.module_sp->GetID() : LLDB_INVALID_UID;
    std::string label =
        FunctionCallLabel{/*discriminator=*/{}, module_id, function->GetID(),
                          mangled.GetStringRef()}
            .toString();

    if (clang::FunctionDecl *fd = GetGenerator().GenerateFunction(
            name.GetStringRef(), func_clike_type, label)) {
      decls.push_back(fd);
      added = true;
    }
  }
  return added;
}

bool ClikeExpressionDeclMap::LookupSymbolFunction(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  const Symbol *symbol = FindCallableSymbol(name);
  if (!symbol)
    return false;

  clang::FunctionDecl *fd =
      GetGenerator().GenerateGenericFunction(name.GetStringRef());
  if (!fd)
    return false;
  BindFunctionDeclToSymbol(fd, symbol);
  decls.push_back(fd);
  return true;
}

const Symbol *ClikeExpressionDeclMap::FindCallableSymbol(ConstString name) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return nullptr;

  // Search for a function by name including symbol-table entries; we only care
  // about matches that are symbol-only (no debug-info Function), since a
  // debug-info function was already tried and failed by the caller.
  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  target->GetImages().FindFunctions(
      name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase, options,
      sc_list);

  // Prefer an external symbol over a file-local one, matching the legacy
  // ClangExpressionDeclMap. Resolve re-exported symbols to their target.
  const Symbol *extern_symbol = nullptr;
  const Symbol *non_extern_symbol = nullptr;
  for (const SymbolContext &sc : sc_list) {
    // Skip anything backed by debug info: that path is handled by
    // LookupFunctions and must not be shadowed by a bare symbol here.
    if (sc.function)
      continue;
    Symbol *symbol = sc.symbol;
    if (!symbol)
      continue;
    if (symbol->GetType() == eSymbolTypeReExported) {
      symbol = symbol->ResolveReExportedSymbol(*target);
      if (!symbol)
        continue;
    }
    // Only code (or indirect/resolver) symbols are callable.
    switch (symbol->GetType()) {
    case eSymbolTypeCode:
    case eSymbolTypeResolver:
    case eSymbolTypeReExported:
      break;
    default:
      continue;
    }
    if (symbol->IsExternal())
      extern_symbol = symbol;
    else
      non_extern_symbol = symbol;
  }

  return extern_symbol ? extern_symbol : non_extern_symbol;
}

void ClikeExpressionDeclMap::BindFunctionDeclToSymbol(clang::FunctionDecl *fd,
                                                      const Symbol *symbol) {
  // Bind the decl to the symbol so the materializer resolves the callee to the
  // symbol's load address (the decl carries no asm label).
  auto *entity = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), m_byte_order, m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(entity);
  entity->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *pv =
      entity->GetParserVars(GetParserID());
  pv->m_named_decl = fd;
  pv->m_llvm_value = nullptr;
  pv->m_lldb_sym = symbol;
}

bool ClikeExpressionDeclMap::LookupGlobalDataSymbol(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Build the symbol context used to pick the best data symbol. Seeding it with
  // the frame's module makes a symbol in the currently-executing module win
  // over an identically-named one in another module (the "conflicting symbol"
  // case), matching the legacy ClangExpressionDeclMap, which searches from the
  // expression's own symbol context.
  SymbolContext sym_ctx;
  sym_ctx.target_sp = target->shared_from_this();
  if (StackFrame *frame = m_exe_ctx.GetFramePtr()) {
    SymbolContext frame_sc =
        frame->GetSymbolContext(lldb::eSymbolContextModule);
    sym_ctx.module_sp = frame_sc.module_sp;
  }

  Status error;
  const Symbol *symbol = sym_ctx.FindBestGlobalDataSymbol(name, error);
  // FindBestGlobalDataSymbol reports an ambiguity (e.g. "Multiple internal
  // symbols found") through `error`; surface it as a parser diagnostic so the
  // expression fails with that message rather than an "undeclared identifier".
  if (!error.Success() && m_diagnostics)
    m_diagnostics->AddDiagnostic(error.AsCString(), lldb::eSeverityError,
                                 DiagnosticOrigin::eDiagnosticOriginLLDB);
  if (!symbol)
    return false;

  // A bare data symbol has no debug type; model it as `void *&` (a reference to
  // pointer-sized storage) so the materializer can bind the decl to the
  // symbol's load address, mirroring the legacy AddOneGenericVariable path.
  clang::QualType void_ptr_ref = m_ast_context->getLValueReferenceType(
      m_ast_context->getPointerType(m_ast_context->VoidTy));

  auto *vd = clang::VarDecl::Create(
      *m_ast_context, const_cast<clang::DeclContext *>(dc),
      clang::SourceLocation(), clang::SourceLocation(),
      &m_ast_context->Idents.get(name.GetStringRef()), void_ptr_ref, nullptr,
      clang::SC_Static);
  decls.push_back(vd);

  auto *entity = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), m_byte_order, m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(entity);
  entity->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *pv =
      entity->GetParserVars(GetParserID());
  pv->m_named_decl = vd;
  pv->m_llvm_value = nullptr;
  pv->m_lldb_sym = symbol;
  // The decl is a reference type, so its value is the storage's address.
  entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
  return true;
}

bool ClikeExpressionDeclMap::LookupGlobalVariable(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  VariableList vars;
  target->GetImages().FindGlobalVariables(name, -1, vars);

  for (size_t i = 0, e = vars.GetSize(); i != e; ++i) {
    VariableSP var = vars.GetVariableAtIndex(i);
    if (!var || var->GetName() != name)
      continue;

    Type *var_type = var->GetType();
    if (!var_type)
      continue;
    CompilerType var_clike_type = var_type->GetFullCompilerType();
    // Only handle variables whose type is described by a TypeSystemClike; other
    // language plugins own their own decl-map path.
    if (!var_clike_type || !var_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    clang::QualType qt = GetGenerator().Generate(var_clike_type);
    if (qt.isNull()) {
      LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for global {0}",
               name);
      continue;
    }

    // Like locals, globals are represented by a reference to their storage
    // (unless the variable is itself a reference), so the materializer can bind
    // the decl to the variable's load address.
    clang::QualType var_qt =
        qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);

    auto *vd = clang::VarDecl::Create(
        *m_ast_context, const_cast<clang::DeclContext *>(dc),
        clang::SourceLocation(), clang::SourceLocation(),
        &m_ast_context->Idents.get(name.GetStringRef()), var_qt, nullptr,
        clang::SC_Static);
    decls.push_back(vd);

    ValueObjectSP valobj = ValueObjectVariable::Create(
        m_exe_ctx.GetBestExecutionContextScope(), var);
    auto *entity = new ClangExpressionVariable(valobj);
    m_found_entities.AddNewlyConstructedVariable(entity);
    entity->EnableParserVars(GetParserID());
    ClangExpressionVariable::ParserVars *pv =
        entity->GetParserVars(GetParserID());
    pv->m_named_decl = vd;
    pv->m_llvm_value = nullptr;
    pv->m_lldb_var = var;
    if (var_qt->isReferenceType())
      entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
    return true;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupType(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Search for a type with this (unqualified) name. The legacy
  // ClangExpressionDeclMap gets type lookups from ClangASTSource; the
  // TypeSystemClike path has no such helper, so do it here.
  TypeResults results;
  TypeQuery query(name.GetStringRef(), TypeQueryOptions::e_exact_match |
                                           TypeQueryOptions::e_find_one);
  target->GetImages().FindTypes(nullptr, query, results);
  lldb::TypeSP type_sp = results.GetFirstType();
  if (!type_sp)
    return false;
  // Skip types that live in a JIT'd expression / utility-function module: those
  // are LLDB-internal artifacts (a previous expression's own structs, emitted
  // with debug info), not real program types. Surfacing one makes a later
  // expression that defines a same-named type -- e.g. the ObjC runtime's
  // `struct ClassInfo` in its class-scan utility functions -- fail with a
  // spurious "redefinition" against the earlier utility function's copy.
  if (lldb::ModuleSP module = type_sp->GetModule())
    if (ObjectFile *obj = module->GetObjectFile())
      if (obj->GetType() == ObjectFile::eTypeJIT)
        return false;

  CompilerType type = type_sp->GetFullCompilerType();
  // Only handle types owned by a TypeSystemClike; other language plugins own
  // their own decl-map path.
  if (!type || !type.GetTypeSystem<TypeSystemClike>())
    return false;

  clang::QualType qt = GetGenerator().Generate(type);
  if (qt.isNull()) {
    LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for type {0}",
             name);
    return false;
  }

  // A typedef must surface its own TypedefDecl (whose name is the alias, e.g.
  // `NamespaceTypedef`), not the decl of the type it aliases. Check this before
  // getAsTagDecl(), which sees through the typedef sugar to the underlying tag
  // (e.g. `S<float>`); returning that tag under the alias name makes clang's
  // name reconciliation assert on a declaration-name mismatch.
  if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
    decls.push_back(tdt->getDecl());
    return true;
  }
  if (clang::TagDecl *tag = qt->getAsTagDecl()) {
    // Same reasoning in the other direction: a debug-info type whose name is a
    // template-id (`S<float>`) generates a ClassTemplateSpecializationDecl
    // named by the bare template (`S`), so returning it for a lookup of the
    // full spelling would again hand clang a decl it cannot file under the
    // name it asked for. An identifier lookup for such a name is already
    // rejected above (see FindExternalVisibleDecls); this keeps every other
    // caller of LookupType honest too.
    if (tag->getIdentifier() && tag->getName() != name.GetStringRef())
      return false;
    // Make sure the members/enumerators are available (e.g. for sizeof or
    // offsetof, which need a complete type).
    if (auto *record = llvm::dyn_cast<clang::RecordDecl>(tag))
      GetGenerator().CompleteRecord(record);
    decls.push_back(tag);
    return true;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupPersistentVariable(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  if (!m_persistent_vars)
    return false;

  lldb::ExpressionVariableSP pvar_sp = m_persistent_vars->GetVariable(name);
  if (!pvar_sp)
    return false;
  auto *pvar = llvm::dyn_cast<ClangExpressionVariable>(pvar_sp.get());
  if (!pvar)
    return false;

  CompilerType pvar_type = pvar->GetCompilerType();
  if (!pvar_type || !pvar_type.GetTypeSystem<TypeSystemClike>())
    return false;

  clang::QualType qt = GetGenerator().Generate(pvar_type);
  if (qt.isNull()) {
    LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for pvar {0}",
             name);
    return false;
  }

  // Persistent variables are referenced through their storage, so hand out a
  // reference-typed VarDecl (unless the variable is itself a reference).
  clang::QualType var_qt =
      qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);
  auto *vd = clang::VarDecl::Create(
      *m_ast_context, const_cast<clang::DeclContext *>(dc),
      clang::SourceLocation(), clang::SourceLocation(),
      &m_ast_context->Idents.get(name.GetStringRef()), var_qt, nullptr,
      clang::SC_Static);
  decls.push_back(vd);

  // Bind the persistent variable (which lives in the persistent state, not in
  // m_found_entities) to this decl so AddValueToStruct can materialize it.
  pvar->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *parser_vars =
      pvar->GetParserVars(GetParserID());
  parser_vars->m_named_decl = vd;
  parser_vars->m_llvm_value = nullptr;
  parser_vars->m_lldb_value.Clear();
  return true;
}

bool ClikeExpressionDeclMap::LookupPersistentType(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  if (!m_persistent_vars)
    return false;

  std::optional<CompilerType> pvar_type =
      m_persistent_vars->GetCompilerTypeFromPersistentDecl(name);
  if (!pvar_type || !*pvar_type || !pvar_type->GetTypeSystem<TypeSystemClike>())
    return false;

  // Regenerate a fresh clang type for the current expression's ASTContext --
  // the type was registered by a previous, now-destroyed expression's parse,
  // so any clang type it was originally converted from is long gone. Only the
  // clike CompilerType (which is context-independent) survived.
  clang::QualType qt = GetGenerator().Generate(*pvar_type);
  if (qt.isNull()) {
    LLDB_LOG(log,
             "ClikeEDM: couldn't generate a parser type for persistent "
             "type {0}",
             name);
    return false;
  }

  // A persistent typedef (`$bar`) must surface its own TypedefDecl (whose
  // name is the alias, e.g. `$bar`), not the decl of the type it aliases --
  // mirrors LookupType's handling of a debug-info typedef.
  if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
    decls.push_back(tdt->getDecl());
    return true;
  }
  if (clang::TagDecl *tag = qt->getAsTagDecl()) {
    // Make sure the members are available (e.g. for `$my_foo.a` or sizeof).
    if (auto *record = llvm::dyn_cast<clang::RecordDecl>(tag))
      GetGenerator().CompleteRecord(record);
    decls.push_back(tag);
    return true;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupRegister(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);

  RegisterContext *reg_ctx = m_exe_ctx.GetRegisterContext();
  if (!reg_ctx)
    return false;

  assert(name.GetStringRef().starts_with("$"));
  llvm::StringRef reg_name = name.GetStringRef().substr(1);

  const RegisterInfo *reg_info = reg_ctx->GetRegisterInfoByName(reg_name);
  if (!reg_info)
    return false;

  TypeSystemClike *scratch = GetScratchClike(m_exe_ctx.GetTargetPtr());
  if (!scratch)
    return false;

  CompilerType clike_type = scratch->GetBuiltinTypeForEncodingAndBitSize(
      reg_info->encoding, reg_info->byte_size * 8);
  if (!clike_type) {
    LLDB_LOG(log, "ClikeEDM: couldn't get a builtin type for register {0}",
             reg_info->name);
    return false;
  }

  clang::QualType qt = GetGenerator().Generate(clike_type);
  if (qt.isNull()) {
    LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for register {0}",
             reg_info->name);
    return false;
  }

  auto *vd = clang::VarDecl::Create(
      *m_ast_context, const_cast<clang::DeclContext *>(dc),
      clang::SourceLocation(), clang::SourceLocation(),
      &m_ast_context->Idents.get(name.GetStringRef()), qt, nullptr,
      clang::SC_Static);
  decls.push_back(vd);

  auto *entity = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), m_byte_order, m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(entity);
  entity->SetName(name.GetStringRef());
  entity->SetRegisterInfo(reg_info);
  entity->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *parser_vars =
      entity->GetParserVars(GetParserID());
  parser_vars->m_named_decl = vd;
  parser_vars->m_llvm_value = nullptr;
  parser_vars->m_lldb_value.Clear();
  entity->m_flags |= ClangExpressionVariable::EVBareRegister;

  LLDB_LOG(log, "ClikeEDM: Added register {0}", reg_info->name);
  return true;
}

bool ClikeExpressionDeclMap::AddPersistentVariable(const clang::NamedDecl *decl,
                                                   ConstString name,
                                                   TypeFromParser type,
                                                   bool is_result,
                                                   bool is_lvalue) {
  Log *log = GetLog(LLDBLog::Expressions);

  // `type` was produced by WrapType, so it is already a TypeSystemClike type
  // living in the scratch TypeSystemClike.
  if (!type) {
    LLDB_LOG(log, "ClikeEDM: persistent variable type couldn't be mapped to a "
                  "TypeSystemClike type");
    return false;
  }

  TypeFromUser user_type(type);

  // The expression result ($0, $1, ...) is materialized as a result variable in
  // the current expression's struct; the materializer wires up its storage.
  if (is_result && m_materializer) {
    Status err;
    uint32_t offset = m_materializer->AddResultVariable(
        user_type, is_lvalue, m_keep_result_in_memory, m_result_delegate, err);
    if (!err.Success()) {
      LLDB_LOG(log, "ClikeEDM: couldn't add result variable: {0}",
               err.AsCString());
      return false;
    }

    auto *var = new ClangExpressionVariable(
        m_exe_ctx.GetBestExecutionContextScope(), name, user_type, m_byte_order,
        m_addr_byte_size);
    m_found_entities.AddNewlyConstructedVariable(var);
    var->EnableParserVars(GetParserID());
    var->GetParserVars(GetParserID())->m_named_decl = decl;
    var->EnableJITVars(GetParserID());
    var->GetJITVars(GetParserID())->m_offset = offset;
    return true;
  }

  // An explicitly-declared persistent variable ($foo = ...) lives in the
  // persistent expression state so it survives across expression evaluations.
  if (!m_persistent_vars)
    return false;

  // Reject a redefinition rather than silently shadowing the existing one.
  if (m_persistent_vars->GetVariable(name)) {
    if (m_diagnostics) {
      std::string msg =
          llvm::formatv("redefinition of persistent variable '{0}'", name)
              .str();
      m_diagnostics->AddDiagnostic(msg, lldb::eSeverityError,
                                   DiagnosticOrigin::eDiagnosticOriginLLDB);
    }
    return false;
  }

  auto *var = llvm::cast<ClangExpressionVariable>(
      m_persistent_vars
          ->CreatePersistentVariable(m_exe_ctx.GetBestExecutionContextScope(),
                                     name, user_type, m_byte_order,
                                     m_addr_byte_size)
          .get());
  if (!var)
    return false;

  var->m_frozen_sp->SetHasCompleteType();

  if (is_result)
    var->m_flags |= ClangExpressionVariable::EVNeedsFreezeDry;
  else
    // Explicitly-declared persistent variables should persist.
    var->m_flags |= ClangExpressionVariable::EVKeepInTarget;

  if (is_lvalue) {
    var->m_flags |= ClangExpressionVariable::EVIsProgramReference;
  } else {
    var->m_flags |= ClangExpressionVariable::EVIsLLDBAllocated;
    var->m_flags |= ClangExpressionVariable::EVNeedsAllocation;
  }

  if (m_keep_result_in_memory)
    var->m_flags |= ClangExpressionVariable::EVKeepInTarget;

  LLDB_LOG(log, "ClikeEDM: created persistent variable {0} with flags {1:x}",
           name, var->m_flags);

  var->EnableParserVars(GetParserID());
  var->GetParserVars(GetParserID())->m_named_decl = decl;
  return true;
}

bool ClikeExpressionDeclMap::AddValueToStruct(const clang::NamedDecl *decl,
                                              ConstString name,
                                              llvm::Value *value, size_t size,
                                              lldb::offset_t alignment) {
  m_struct_laid_out = false;

  if (ClangExpressionVariable::FindVariableInList(m_struct_members, decl,
                                                  GetParserID()))
    return true;

  ClangExpressionVariable *var = ClangExpressionVariable::FindVariableInList(
      m_found_entities, decl, GetParserID());
  // A persistent variable ($0, $foo, ...) lives in the persistent state rather
  // than in m_found_entities; look for it there.
  bool is_persistent_variable = false;
  if (!var && m_persistent_vars) {
    var = ClangExpressionVariable::FindVariableInList(*m_persistent_vars, decl,
                                                      GetParserID());
    is_persistent_variable = true;
  }
  if (!var)
    return false;

  ClangExpressionVariable::ParserVars *parser_vars =
      var->GetParserVars(GetParserID());
  parser_vars->m_llvm_value = value;

  var->EnableJITVars(GetParserID());
  ClangExpressionVariable::JITVars *jit_vars = var->GetJITVars(GetParserID());
  jit_vars->m_alignment = alignment;
  jit_vars->m_size = size;

  m_struct_members.AddVariable(var->shared_from_this());

  if (m_materializer) {
    Status err;
    uint32_t member_offset = 0;
    if (is_persistent_variable) {
      lldb::ExpressionVariableSP var_sp(var->shared_from_this());
      member_offset =
          m_materializer->AddPersistentVariable(var_sp, nullptr, err);
    } else if (parser_vars->m_lldb_sym)
      member_offset = m_materializer->AddSymbol(*parser_vars->m_lldb_sym, err);
    else if (const RegisterInfo *reg_info = var->GetRegisterInfo())
      member_offset = m_materializer->AddRegister(*reg_info, err);
    else if (parser_vars->m_lldb_var)
      member_offset = m_materializer->AddVariable(parser_vars->m_lldb_var, err);
    else if (parser_vars->m_lldb_valobj_provider)
      member_offset = m_materializer->AddValueObject(
          name, parser_vars->m_lldb_valobj_provider, err);
    if (!err.Success())
      return false;
    jit_vars->m_offset = member_offset;
  }
  return true;
}

bool ClikeExpressionDeclMap::DoStructLayout() {
  if (m_struct_laid_out)
    return true;
  if (!m_materializer)
    return false;
  m_struct_alignment = m_materializer->GetStructAlignment();
  m_struct_size = m_materializer->GetStructByteSize();
  m_struct_laid_out = true;
  return true;
}

bool ClikeExpressionDeclMap::GetStructInfo(uint32_t &num_elements, size_t &size,
                                           lldb::offset_t &alignment) {
  if (!m_struct_laid_out)
    return false;
  num_elements = m_struct_members.GetSize();
  size = m_struct_size;
  alignment = m_struct_alignment;
  return true;
}

bool ClikeExpressionDeclMap::GetStructElement(const clang::NamedDecl *&decl,
                                              llvm::Value *&value,
                                              lldb::offset_t &offset,
                                              ConstString &name,
                                              uint32_t index) {
  if (!m_struct_laid_out || index >= m_struct_members.GetSize())
    return false;

  ExpressionVariableSP member_sp(m_struct_members.GetVariableAtIndex(index));
  if (!member_sp)
    return false;

  auto *var = llvm::cast<ClangExpressionVariable>(member_sp.get());
  ClangExpressionVariable::ParserVars *parser_vars =
      var->GetParserVars(GetParserID());
  ClangExpressionVariable::JITVars *jit_vars = var->GetJITVars(GetParserID());
  if (!parser_vars || !jit_vars)
    return false;

  decl = parser_vars->m_named_decl;
  value = parser_vars->m_llvm_value;
  offset = jit_vars->m_offset;
  name = member_sp->GetName();
  return true;
}

lldb::addr_t ClikeExpressionDeclMap::GetSymbolAddress(ConstString name,
                                                      lldb::SymbolType type) {
  if (!m_target)
    return LLDB_INVALID_ADDRESS;

  SymbolContextList sc_list;
  m_target->GetImages().FindSymbolsWithNameAndType(name, type, sc_list);
  for (const SymbolContext &sc : sc_list) {
    if (sc.symbol) {
      Address addr = sc.symbol->GetAddress();
      lldb::addr_t load_addr = addr.GetLoadAddress(m_target.get());
      if (load_addr != LLDB_INVALID_ADDRESS)
        return load_addr;
    }
  }
  return LLDB_INVALID_ADDRESS;
}
