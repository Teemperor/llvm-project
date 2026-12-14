//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "ClangExpressionUtil.h"
#include "ClangModulesDeclVendor.h"
#include "ClangPersistentVariables.h"
#include "ClangTypeConverter.h"

#include "Plugins/ExpressionParser/Clang/CppModuleHandler.h"
#include "Plugins/Language/ObjC/ObjCLanguage.h"
#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Mangled.h"
#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Expression/DiagnosticManager.h"
#include "lldb/Expression/Expression.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Block.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/CompilerDecl.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/ObjectFile.h"
#include "lldb/Symbol/Symbol.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/SymbolFile.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Symbol/VariableList.h"
#include "lldb/Target/RegisterContext.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"
#include "lldb/ValueObject/ValueObjectVariable.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/DeclarationName.h"
#include "clang/Basic/OperatorKinds.h"
#include "clang/Sema/ExternalSemaSource.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/SaveAndRestore.h"

#include <algorithm>
#include <functional>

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
  void CompleteType(clang::ObjCInterfaceDecl *iface_decl) override {
    m_map.CompleteType(iface_decl);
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

  void StartedQualifiedLookup(const clang::DeclContext *dc) override {
    m_map.StartedQualifiedLookup(dc);
  }

  void FinishedQualifiedLookup(const clang::DeclContext *dc) override {
    m_map.FinishedQualifiedLookup(dc);
  }

private:
  ClikeExpressionDeclMap &m_map;
};
} // namespace

ClikeExpressionDeclMap::ClikeExpressionDeclMap(
    bool keep_result_in_memory,
    Materializer::PersistentVariableDelegate *result_delegate,
    const lldb::TargetSP &target, ValueObject *ctx_obj,
    bool ignore_context_qualifiers)
    : m_target(target), m_ctx_obj(ctx_obj), m_result_delegate(result_delegate),
      m_keep_result_in_memory(keep_result_in_memory),
      m_ignore_context_qualifiers(ignore_context_qualifiers) {}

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

void ClikeExpressionDeclMap::CompleteType(clang::TagDecl *tag_decl) {
  if (m_ast_context)
    GetGenerator().CompleteRecord(tag_decl);
}

void ClikeExpressionDeclMap::CompleteType(
    clang::ObjCInterfaceDecl *iface_decl) {
  if (m_ast_context)
    GetGenerator().CompleteObjCInterface(iface_decl);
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

bool ClikeExpressionDeclMap::FindExternalVisibleDecls(
    const clang::DeclContext *dc, clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (!m_ast_context)
    return false;

  // An overloaded operator (`operator==`, `operator+`, ...) is looked up by a
  // special DeclarationName that carries no identifier, so it never reaches the
  // identifier-based path below. Resolve it to the matching free operator
  // function(s) in the target so `a == b` / `operator==(a, b)` bind to them.
  if (name.getNameKind() == clang::DeclarationName::CXXOperatorName) {
    // Only genuine references from the expression (not the reconciliation
    // lookups clang runs while we synthesize decls) should trigger the
    // whole-module function search; see the note below.
    if (IsGeneratingDecls())
      return false;
    // Placing a generated operator decl into its (external-visible) namespace
    // makes clang reconcile the operator name there, routing an operator lookup
    // back into this function; don't re-resolve while that is in flight.
    if (m_resolving_operators)
      return false;
    // Utility functions never call target operators, and the search is
    // expensive: it resolves every operator with this spelling in every module,
    // which can take over a second on a large C++ program.
    if (!m_lookups_enabled)
      return false;
    if (llvm::isa<clang::TranslationUnitDecl>(dc))
      return LookupOperatorFunctions(dc, name, decls);
    // A qualified operator reference (`A::operator<`). The namespace decl may
    // have been created by the generator, so build its routing map on demand.
    if (const auto *nsd = llvm::dyn_cast<clang::NamespaceDecl>(dc)) {
      if (m_namespace_maps.count(nsd) || EnsureGeneratorNamespaceMap(nsd))
        return LookupOperatorFunctions(dc, name, decls, nsd);
    }
    return false;
  }

  clang::IdentifierInfo *ii = name.getAsIdentifierInfo();
  if (!ii)
    return false;
  llvm::StringRef sname = ii->getName();

  // A name like `basic_string<char, ...>` can't come from the expression; it's
  // clang looking up one of our records named by its full template-id.
  // Answering would generate a second decl named `basic_string` and trip the
  // "Declaration name mismatch" assertion.
  if (sname.contains('<'))
    return false;

  // In ObjC, let clang use its builtin id/Class/SEL/Protocol. Answering from
  // debug info or `$__lldb_local_vars` would make them ambiguous or shadow them
  // with a local. Mirrors ClangASTSource::IgnoreName.
  if (m_ast_context->getLangOpts().ObjC &&
      (sname == "id" || sname == "Class" || sname == "SEL" ||
       sname == "Protocol"))
    return false;

  // Placing a generated decl into an external-visible context makes clang look
  // the name up again here. Key on the name only, like
  // ClangASTSource::m_active_lookups, because e.g. placing into an inline
  // namespace calls back for the parent namespace instead.
  if (!m_active_lookups.insert(ii).second)
    return false;
  llvm::scope_exit end_lookup([&] { m_active_lookups.erase(ii); });

  if (const auto *nsd = llvm::dyn_cast<clang::NamespaceDecl>(dc))
    return FindVisibleDeclsInNamespace(nsd, sname, decls);

  if (const auto *rd = llvm::dyn_cast<clang::RecordDecl>(dc))
    return FindVisibleDeclsInRecord(rd, name, sname, decls);

  if (llvm::isa<clang::TranslationUnitDecl>(dc))
    return FindVisibleDeclsInTranslationUnit(dc, name, sname, decls);
  return false;
}

bool ClikeExpressionDeclMap::FindVisibleDeclsInNamespace(
    const clang::NamespaceDecl *nsd, llvm::StringRef sname,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (nsd->getName() == "$__lldb_local_vars")
    return LookupLocalVariable(nsd, ConstString(sname), decls);
  // A member lookup inside a real C++ namespace. The decl may be one we
  // created for an identifier reference (already registered) or one the
  // generator created while placing a namespace-scoped type; build the
  // routing map on demand for the latter.
  if (m_namespace_maps.count(nsd) || EnsureGeneratorNamespaceMap(nsd)) {
    // Placing a generated record into the namespace makes clang look its name
    // up here. Servicing such internal lookups would recurse, and genuine
    // references are resolved outside generation.
    if (IsGeneratingDecls())
      return false;
    return LookupInNamespace(nsd, ConstString(sname), decls);
  }
  return false;
}

bool ClikeExpressionDeclMap::FindVisibleDeclsInRecord(
    const clang::RecordDecl *rd, clang::DeclarationName name,
    llvm::StringRef sname, llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  // Records keep external visible storage so nested types can be generated
  // lazily (eagerly emitting them would recurse for libc++ containers). That
  // routes all of the record's lookups here, so also return its ordinary
  // members.
  if (clang::NamedDecl *nested = GetGenerator().LookupNestedType(rd, sname)) {
    decls.push_back(nested);
    return true;
  }
  for (clang::Decl *d : rd->decls()) {
    auto *nd = llvm::dyn_cast<clang::NamedDecl>(d);
    if (nd && nd->getDeclName() == name)
      decls.push_back(nd);
  }
  return !decls.empty();
}

bool ClikeExpressionDeclMap::FindVisibleDeclsInTranslationUnit(
    const clang::DeclContext *dc, clang::DeclarationName name,
    llvm::StringRef sname, llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (sname == "$__lldb_class") {
    LookUpLldbClass(name, decls);
    return !decls.empty();
  }
  if (sname == "$__lldb_objc_class") {
    LookUpLldbObjCClass(name, decls);
    return !decls.empty();
  }
  if (sname == "$__lldb_local_vars") {
    CreateLocalVarsNamespace(dc, decls);
    return !decls.empty();
  }
  // A persistent expression variable ($0, $1, $foo, ...) referenced by the
  // expression, but not one of the internal $__lldb_* names.
  if (sname.starts_with("$") && !sname.starts_with("$__lldb")) {
    if (LookupPersistentVariable(dc, ConstString(sname), decls))
      return true;
    // Don't service internal lookups during generation (see
    // FindVisibleDeclsInNamespace).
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
  // A free function or global variable referenced by the expression
  // (e.g. `globalFuncCall()` or `g_global`).
  if (!sname.starts_with("$")) {
    // Disabled only for self-contained utility functions. Otherwise Sema
    // probing e.g. `dlopen` while parsing the function's own declaration of it
    // would get a symbol-only decl, making later calls ambiguous.
    if (!m_lookups_enabled)
      return false;
    // Don't service internal lookups during generation. A module-wide
    // FindFunctions per such name made completing large types (e.g.
    // clang::Sema) effectively never finish.
    if (IsGeneratingDecls())
      return false;
    // Look up frame locals even when they aren't injected into
    // `$__lldb_local_vars`, like ClangExpressionDeclMap. A context-object
    // evaluation is scoped to the object, so locals must not shadow its members
    // there.
    if (!m_ctx_obj && LookupLocalVariable(dc, ConstString(sname), decls))
      return true;
    // Unqualified name: first honor the frame's enclosing namespace scope
    // (an expression in `A::B::f` should see names in `A::B`, then `A`), then
    // fall through to a global-scope search.
    if (LookupInFrameNamespaces(dc, ConstString(sname), decls))
      return true;
    // Static data members of the frame's class (e.g. `s_a` for `A::s_a`) are
    // rejected by the global search below, so resolve them here.
    if (LookupInFrameClass(dc, ConstString(sname), decls))
      return true;
    // A name at file scope can refer to a global variable or a function.
    // Prefer the variable (an object shadows a function of the same name in
    // C/C++ unqualified lookup), then fall back to functions.
    bool found =
        LookupGlobalVariable(dc, ConstString(sname),
                             /*module=*/nullptr, CompilerDeclContext(), decls);
    if (!found)
      found = LookupFunctions(dc, ConstString(sname), /*module=*/nullptr,
                              CompilerDeclContext(), decls);
    // Also return a type or namespace of the same name: a variable hides it for
    // a bare `D`, but `D::i` must still find the class. Clang picks the right
    // one for the context.
    found |= LookupType(dc, ConstString(sname), /*module=*/nullptr,
                        CompilerDeclContext(), decls);
    found |= LookupNamespace(dc, ConstString(sname), decls);
    // Persistent types aren't backed by debug info. Only tried after all
    // debug-info candidates missed so they never shadow a real type.
    if (!found)
      found = LookupPersistentType(dc, ConstString(sname), decls);
    // Tried before the symbol fallback so a module function like `getpid` gets
    // its real signature instead of `__unknown_anytype`.
    if (!found)
      found = LookupModuleFunctions(dc, ConstString(sname), decls);
    // Last resort: a code symbol without debug info (e.g. `strlen`). The
    // expression must cast the call to a concrete type.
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

/// The namespace that the function whose decl context is \p function_ctx is
/// declared in directly, i.e. not for a member function.
static const clike::Namespace *
GetFunctionNamespace(const CompilerDeclContext &function_ctx) {
  if (!llvm::isa_and_nonnull<TypeSystemClike>(function_ctx.GetTypeSystem()))
    return nullptr;
  const clike::DeclarationContext *ctx = TypeSystemClike::GetDeclarationContext(
      function_ctx.GetOpaqueDeclContext());
  if (const auto *scope = llvm::dyn_cast_or_null<clike::FunctionScope>(ctx))
    ctx = scope->GetParent();
  return llvm::dyn_cast_or_null<clike::Namespace>(ctx);
}

bool ClikeExpressionDeclMap::LookupFunctions(
    const clang::DeclContext *dc, ConstString name, lldb::ModuleSP module,
    const CompilerDeclContext &scope,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls,
    llvm::StringSet<> *shared_seen, llvm::StringRef require_ns_name) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  if (scope.IsValid() && module && require_ns_name.empty()) {
    // A namespace-scoped lookup: restrict to functions declared in that
    // namespace, matching only the basename.
    module->FindFunctions(name, scope, lldb::eFunctionNameTypeBase, options,
                          sc_list);
  } else {
    target->GetImages().FindFunctions(
        name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase,
        options, sc_list);
  }

  // A file-local `static` function in the frame's CU hides same-signature
  // functions from other CUs, so order those first for the signature dedup
  // below.
  std::vector<SymbolContext> ordered(sc_list.begin(), sc_list.end());
  if (!scope.IsValid()) {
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
  }

  clang::ASTContext &ast = *m_ast_context;
  bool added = false;
  // FindFunctions can return the same function several times, and distinct
  // functions can share a signature (e.g. a `static` function in several CUs).
  // Identical FunctionDecls would make the call ambiguous, so dedup by
  // signature. A shared set lets an inner scope's overload hide an outer one.
  llvm::StringSet<> local_seen;
  llvm::StringSet<> &seen_signatures = shared_seen ? *shared_seen : local_seen;
  for (const SymbolContext &sc : ordered) {
    Function *function = sc.function;
    if (!function)
      continue;
    // When restricting to a named namespace (the lumping fallback), keep only
    // functions whose immediate enclosing namespace has that basename, e.g.
    // `A::B::func` for `require_ns_name == "B"`.
    if (!require_ns_name.empty()) {
      const clike::Namespace *fn_ns =
          GetFunctionNamespace(function->GetDeclContext());
      if (!fn_ns || fn_ns->GetName().GetName() != require_ns_name)
        continue;
    }
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    if (!func_clike_type || !func_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    if (!seen_signatures.insert(func_clike_type.GetTypeName())
             .second)
      continue;

    // The same target function can be reached by more than one lookup for a
    // single call (ordinary unqualified lookup plus argument-dependent lookup);
    // reuse the FunctionDecl generated the first time so the two lookups do not
    // produce two identical-signature decls (which clang reports as ambiguous).
    if (clang::FunctionDecl *cached =
            m_generated_functions.lookup(function->GetID())) {
      decls.push_back(cached);
      added = true;
      continue;
    }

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
      // Register the decl before placing it: placing it makes clang look the
      // name up again, and that reentrant lookup must reuse this decl rather
      // than create an identical one.
      m_generated_functions[function->GetID()] = fd;
      // A namespace-scoped function must live in the namespace decl so its
      // (mangled) qualified name is correct and clang finds it there.
      if (dc && dc != ast.getTranslationUnitDecl()) {
        fd->setDeclContext(const_cast<clang::DeclContext *>(dc));
        const_cast<clang::DeclContext *>(dc)->addDecl(fd);
      }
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

bool ClikeExpressionDeclMap::LookupModuleFunctions(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Only consult the module vendor if a module was already imported. Creating
  // one would start a Clang module compiler for every symbol-only call.
  auto *persistent = llvm::dyn_cast_or_null<ClangPersistentVariables>(
      target->GetPersistentExpressionStateForLanguage(eLanguageTypeC));
  if (!persistent)
    return false;
  std::shared_ptr<ClangModulesDeclVendor> vendor =
      persistent->GetExistingClangModulesDeclVendor();
  if (!vendor)
    return false;

  std::vector<CompilerDecl> found;
  if (!vendor->FindDecls(name, /*append=*/false, /*max_matches=*/UINT32_MAX,
                         found))
    return false;

  TypeSystemClike *scratch = GetScratchClike(target);
  if (!scratch)
    return false;

  bool added = false;
  llvm::StringSet<> seen_signatures;
  for (const CompilerDecl &cd : found) {
    auto *fn = llvm::dyn_cast_or_null<clang::FunctionDecl>(
        static_cast<clang::Decl *>(cd.GetOpaqueDecl()));
    if (!fn)
      continue;
    // Translate the module's clang FunctionDecl type back into a cpp
    // FunctionType. The type lives in the vendor's own ASTContext, so drive the
    // converter over that context (its reconstruction paths query layout/sugar
    // there); the reconstructed type is owned by the scratch TypeSystemClike.
    ClangTypeConverter converter(GetGenerator(), *scratch,
                                 &fn->getASTContext());
    CompilerType func_clike_type = converter.Convert(fn->getType());
    if (!func_clike_type)
      continue;

    // Distinct overloads must stay distinct, but FindDecls / redeclarations can
    // surface the same signature twice; dedup so clang doesn't see an ambiguous
    // set.
    if (!seen_signatures.insert(func_clike_type.GetTypeName())
             .second)
      continue;

    // The call is lowered through the target symbol (like
    // LookupSymbolFunction); a module function with no loadable symbol can't be
    // called.
    const Symbol *symbol = FindCallableSymbol(name);
    if (!symbol)
      continue;

    clang::FunctionDecl *fd = GetGenerator().GenerateFunction(
        name.GetStringRef(), func_clike_type, /*asm_label=*/{},
        /*is_extern_c=*/fn->isExternC());
    if (!fd)
      continue;
    BindFunctionDeclToSymbol(fd, symbol);
    decls.push_back(fd);
    added = true;
  }
  return added;
}

bool ClikeExpressionDeclMap::LookupGlobalDataSymbol(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Seed the symbol context with the frame's module so a symbol in the current
  // module wins over same-named ones elsewhere, like ClangExpressionDeclMap.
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

bool ClikeExpressionDeclMap::LookupOperatorFunctions(
    const clang::DeclContext *dc, clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls,
    const clang::NamespaceDecl *scope_ns) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Guard against the reentrant operator lookup clang runs while we add a
  // generated operator decl into its external-visible namespace below.
  llvm::SaveAndRestore<bool> resolving(m_resolving_operators, true);

  // Reconstruct the `operator<X>` spelling used by debug info. Word operators
  // need a space (`operator new`).
  clang::OverloadedOperatorKind oo = name.getCXXOverloadedOperator();
  const char *spelling = clang::getOperatorSpelling(oo);
  if (!spelling)
    return false;
  llvm::StringRef spelling_ref(spelling);
  const char *sep =
      (!spelling_ref.empty() && llvm::isAlpha(spelling_ref.front())) ? " " : "";
  ConstString search_name((llvm::Twine("operator") + sep + spelling_ref).str());

  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  target->GetImages().FindFunctions(
      search_name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase,
      options, sc_list);

  bool added = false;
  for (const SymbolContext &sc : sc_list) {
    Function *function = sc.function;
    if (!function)
      continue;
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    if (!func_clike_type || !func_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    // A qualified lookup (`A::operator<`) must only surface operators that
    // actually live in the requested namespace; skip any operator declared
    // elsewhere (including global scope).
    clang::DeclContext *op_dc = GetOperatorDeclContext(function);
    if (scope_ns && op_dc != static_cast<const clang::DeclContext *>(scope_ns))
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

    // Name the generated decl with the operator DeclarationName so operator
    // syntax (`a == b`) and the explicit `operator==(a, b)` spelling both bind
    // to it during overload resolution.
    clang::FunctionDecl *fd =
        GetGenerator().GenerateFunction(name, func_clike_type, label);
    if (!fd)
      continue;

    // Place a namespace-scoped operator (e.g. `A::operator<`) in its namespace
    // so ADL finds it for `b < b`, and so it gets the right mangled name.
    if (op_dc && op_dc != m_ast_context->getTranslationUnitDecl()) {
      m_ast_context->getTranslationUnitDecl()->removeDecl(fd);
      fd->setDeclContext(op_dc);
      fd->setLexicalDeclContext(op_dc);
      op_dc->addDecl(fd);
    }
    decls.push_back(fd);
    added = true;
  }
  return added;
}

clang::DeclContext *
ClikeExpressionDeclMap::GetOperatorDeclContext(Function *function) {
  if (!function)
    return nullptr;
  CompilerDeclContext ctx = function->GetDeclContext();
  if (!ctx || !llvm::isa_and_nonnull<TypeSystemClike>(ctx.GetTypeSystem()))
    return nullptr;
  // A free operator declared directly at global scope has no enclosing
  // TypeSystemClike namespace; keep it at translation-unit scope.
  const clike::Namespace *clike_ns = GetFunctionNamespace(ctx);
  if (!clike_ns)
    return nullptr;
  return GetGenerator().GetDeclContextForNamespace(clike_ns);
}

/// The type of the object an expression is evaluated against: the context
/// object, or the pointee of the frame's `this`. Returns an invalid type if
/// there is none.
CompilerType ClikeExpressionDeclMap::GetLldbClassType() {
  // For a context-object evaluation, `this` is the context object, so
  // unqualified names resolve to its members. Mirrors
  // ClangExpressionDeclMap::LookUpLldbClass.
  if (m_ctx_obj) {
    // `this` is bound to the context object's address. A computed rvalue has
    // none, so fail like ClangExpressionDeclMap does when `AddressOf` fails.
    Status status;
    lldb::ValueObjectSP ctx_obj_ptr = m_ctx_obj->AddressOf(status);
    if (!ctx_obj_ptr || status.Fail())
      return CompilerType();
    return m_ctx_obj->GetCompilerType();
  }

  StackFrame *frame = m_exe_ctx.GetFramePtr();
  if (!frame)
    return CompilerType();

  // The enclosing method's object type is the pointee of the frame's `this`.
  VariableListSP vars = frame->GetInScopeVariableList(true);
  VariableSP this_var =
      vars ? vars->FindVariable(ConstString("this")) : VariableSP();
  if (!this_var)
    return CompilerType();
  Type *this_type = this_var->GetType();
  if (!this_type)
    return CompilerType();
  CompilerType class_clike_type =
      this_type->GetForwardCompilerType().GetPointeeType();

  // In a lambda that captured `this`, use the class of the captured `this`
  // member (`__this` for CodeView) rather than the closure type.
  if (ValueObjectSP this_valobj =
          ValueObjectVariable::Create(frame, this_var)) {
    ValueObjectSP captured = this_valobj->GetChildMemberWithName("this");
    if (!captured)
      captured = this_valobj->GetChildMemberWithName("__this");
    if (captured) {
      CompilerType captured_pointee =
          captured->GetCompilerType().GetPointeeType();
      if (captured_pointee)
        class_clike_type = captured_pointee;
    }
  }
  return class_clike_type;
}

/// Declare `void $__lldb_expr(void *)` in \p record so the wrapper's
/// out-of-line `$__lldb_class::$__lldb_expr` definition has a matching
/// declaration (and thus an implicit `this`). Mirror the cv-qualifiers of the
/// frame's actual method so the implicit `this` is `const`/`volatile` too.
static void AddLldbExprMethod(clang::ASTContext &ast,
                              clang::CXXRecordDecl *record, bool this_is_const,
                              bool this_is_volatile) {
  clang::FunctionProtoType::ExtProtoInfo epi;
  if (this_is_const || this_is_volatile) {
    clang::Qualifiers quals = epi.TypeQuals;
    if (this_is_const)
      quals.addConst();
    if (this_is_volatile)
      quals.addVolatile();
    epi.TypeQuals = quals;
  }
  clang::QualType param_types[] = {ast.VoidPtrTy};
  clang::QualType method_qt = ast.getFunctionType(ast.VoidTy, param_types, epi);
  auto *method =
      clang::CXXMethodDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  method->setDeclContext(record);
  method->setDeclName(&ast.Idents.get("$__lldb_expr"));
  method->setType(method_qt);
  method->setStorageClass(clang::SC_None);
  method->setConstexprKind(clang::ConstexprSpecKind::Unspecified);
  method->setAccess(clang::AS_public);
  method->addAttr(clang::UsedAttr::CreateImplicit(ast));
  auto *param =
      clang::ParmVarDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  param->setDeclContext(method);
  param->setType(ast.VoidPtrTy);
  param->setStorageClass(clang::SC_None);
  method->setParams({param});
  record->addDecl(method);
}

void ClikeExpressionDeclMap::LookUpLldbClass(
    clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  CompilerType class_clike_type = GetLldbClassType();
  if (!class_clike_type || !class_clike_type.GetTypeSystem<TypeSystemClike>())
    return;

  // The injected `$__lldb_expr` method must have the cv-qualifiers of the
  // frame's `this` so overload resolution and const checks work. Strip them
  // from the class type itself.
  bool this_is_const = false;
  bool this_is_volatile = false;
  {
    // DWARF nests one qualifier per node, so `const volatile T` is a stack of
    // CVQualifiedType nodes; walk the whole chain to collect the flags and to
    // reach the unqualified record used for the class type itself.
    unsigned quals = class_clike_type.GetTypeQualifiers();
    // `--c++-ignore-context-qualifiers` drops the method's cv-qualifiers so
    // members can be mutated; the wrapper's out-of-line definition is then
    // emitted unqualified too (see ClangExpressionSourceCode), so keep them in
    // sync here.
    if (!m_ignore_context_qualifiers) {
      this_is_const = (quals & 0x1) != 0;
      this_is_volatile = (quals & 0x4) != 0;
    }
    auto ts = class_clike_type.GetTypeSystem<TypeSystemClike>();
    while (auto *cv = llvm::dyn_cast<clike::CVQualifiedType>(
               TypeSystemClike::GetClikeType(
                   class_clike_type.GetOpaqueQualType()))) {
      if (!ts)
        break;
      class_clike_type = ts->GetCompilerType(cv->GetUnderlyingType());
    }
  }
  if (!class_clike_type)
    return;

  clang::QualType class_qt = GetGenerator().Generate(class_clike_type);
  if (class_qt.isNull())
    return;

  clang::ASTContext &ast = *m_ast_context;

  // Only records can host the injected method. For other context objects only
  // emit the typedef, so the wrapper fails to compile like it does with
  // TypeSystemClang.
  auto *record = class_qt->getAsCXXRecordDecl();
  if (record) {
    // Make sure members are available for unqualified lookup.
    GetGenerator().CompleteRecord(record);
    // A record with no definition anywhere (e.g. -flimit-debug-info) stays a
    // forward declaration, and adding a member to it asserts. Skip the method
    // so the wrapper fails with an "incomplete type" error, like
    // ClangExpressionDeclMap::AddContextClassType.
    if (!record->hasDefinition()) {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClikeEDM: $__lldb_class type {0} has no definition; not "
               "injecting $__lldb_expr",
               record->getQualifiedNameAsString());
      record = nullptr;
    }
  }
  if (record)
    AddLldbExprMethod(ast, record, this_is_const, this_is_volatile);

  // Provide the `$__lldb_class` typedef the wrapper names.
  clang::TypeSourceInfo *ti = ast.getTrivialTypeSourceInfo(class_qt);
  auto *td = clang::TypedefDecl::Create(
      ast, ast.getTranslationUnitDecl(), clang::SourceLocation(),
      clang::SourceLocation(), name.getAsIdentifierInfo(), ti);
  decls.push_back(td);
}

void ClikeExpressionDeclMap::LookUpLldbObjCClass(
    clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  CompilerType class_clike_type;

  // For a context-object evaluation, use the object's interface so the injected
  // method's `self` has its type.
  if (m_ctx_obj) {
    // A computed rvalue has no live address to bind `self` to; refuse so the
    // wrapper fails to compile rather than silently evaluating.
    Status status;
    lldb::ValueObjectSP ctx_obj_ptr = m_ctx_obj->AddressOf(status);
    if (!ctx_obj_ptr || status.Fail())
      return;
    // The context object is the ObjC object itself; its type is the interface
    // (or a pointer to it). Take the pointee when it is a pointer.
    CompilerType ctx_type = m_ctx_obj->GetCompilerType();
    class_clike_type =
        ctx_type.IsPointerType(nullptr) ? ctx_type.GetPointeeType() : ctx_type;
  } else {
    StackFrame *frame = m_exe_ctx.GetFramePtr();
    if (!frame)
      return;

    // In a class method `self` is a `Class`, so the interface can't be
    // recovered from it. Look it up by the name in `+[Class sel]` instead,
    // which also handles classes only known to the ObjC runtime.
    SymbolContext sym_ctx =
        frame->GetSymbolContext(lldb::eSymbolContextFunction);
    llvm::StringRef fname = sym_ctx.function
                                ? sym_ctx.function->GetName().GetStringRef()
                                : llvm::StringRef();
    std::optional<ObjCLanguage::ObjCMethodName> method_name =
        ObjCLanguage::ObjCMethodName::Create(fname, /*strict=*/true);
    if (method_name && method_name->IsClassMethod()) {
      llvm::StringRef class_name = method_name->GetClassName();
      if (class_name.empty())
        return;
      llvm::SmallVector<clang::NamedDecl *, 1> type_decls;
      if (!LookupType(m_ast_context->getTranslationUnitDecl(),
                      ConstString(class_name), /*module=*/nullptr,
                      CompilerDeclContext(), type_decls))
        return;
      for (clang::NamedDecl *type_decl : type_decls) {
        if (auto *iface_decl =
                llvm::dyn_cast<clang::ObjCInterfaceDecl>(type_decl)) {
          decls.push_back(iface_decl);
          return;
        }
      }
      return;
    }

    // In an instance method the interface is the pointee of `self`, so
    // unqualified ivar names resolve as accesses on `self`.
    VariableListSP vars = frame->GetInScopeVariableList(true);
    VariableSP self_var =
        vars ? vars->FindVariable(ConstString("self")) : VariableSP();
    if (!self_var)
      return;
    Type *self_type = self_var->GetType();
    if (!self_type)
      return;

    CompilerType self_clike_type = self_type->GetForwardCompilerType();
    // `self` is a pointer to the interface (an ObjC object pointer); the class
    // is its pointee.
    class_clike_type = self_clike_type.GetPointeeType();
  }
  if (!class_clike_type || !class_clike_type.GetTypeSystem<TypeSystemClike>())
    return;

  clang::QualType class_qt = GetGenerator().Generate(class_clike_type);
  if (class_qt.isNull())
    return;

  // The generated type for an ObjCInterfaceType is an ObjCInterfaceType (an
  // ObjCObjectType); pull out its ObjCInterfaceDecl and make its ivars
  // available for unqualified lookup through `self`.
  clang::ObjCInterfaceDecl *iface_decl = nullptr;
  if (const auto *obj_type = class_qt->getAs<clang::ObjCObjectType>())
    iface_decl = obj_type->getInterface();
  if (!iface_decl)
    return;
  GetGenerator().CompleteObjCInterface(iface_decl);

  // Hand clang the real interface decl as the answer for `$__lldb_objc_class`.
  // The wrapper declares `@interface $__lldb_objc_class (...)`; clang tolerates
  // the returned interface carrying its true name (e.g. `A`), mirroring the
  // legacy NameSearchContext::AddTypeDecl ObjC path.
  decls.push_back(iface_decl);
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

  // No local matched. Lambda captures are also exposed as locals, so look them
  // up as members of the closure object, like ClangExpressionDeclMap.
  auto find_capture = [](ConstString varname, StackFrame *f) -> ValueObjectSP {
    if (auto lambda = ClangExpressionUtil::GetLambdaValueObject(f))
      return lambda->GetChildMemberWithName(varname);
    return nullptr;
  };
  if (ValueObjectSP capture = find_capture(name, frame)) {
    CompilerType capture_type = capture->GetCompilerType();
    if (!capture_type || !capture_type.GetTypeSystem<TypeSystemClike>())
      return false;
    clang::QualType qt = GetGenerator().Generate(capture_type);
    if (qt.isNull()) {
      LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for capture {0}",
               name);
      return false;
    }
    clang::QualType var_qt =
        qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);
    auto *vd = clang::VarDecl::Create(
        *m_ast_context, const_cast<clang::DeclContext *>(dc),
        clang::SourceLocation(), clang::SourceLocation(),
        &m_ast_context->Idents.get(name.GetStringRef()), var_qt, nullptr,
        clang::SC_Static);
    decls.push_back(vd);

    auto *entity = new ClangExpressionVariable(capture);
    m_found_entities.AddNewlyConstructedVariable(entity);
    entity->EnableParserVars(GetParserID());
    ClangExpressionVariable::ParserVars *pv =
        entity->GetParserVars(GetParserID());
    pv->m_named_decl = vd;
    pv->m_llvm_value = nullptr;
    pv->m_lldb_valobj_provider = std::move(find_capture);
    if (var_qt->isReferenceType())
      entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
    return true;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupGlobalVariable(
    const clang::DeclContext *dc, ConstString name, lldb::ModuleSP module,
    const CompilerDeclContext &scope,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Search for a global (or file-static) variable by name, either restricted to
  // a namespace (in one module) or across the whole target.
  VariableList vars;
  if (scope.IsValid() && module)
    module->FindGlobalVariables(name, scope, -1, vars);
  else
    target->GetImages().FindGlobalVariables(name, -1, vars);

  for (size_t i = 0, e = vars.GetSize(); i != e; ++i) {
    VariableSP var = vars.GetVariableAtIndex(i);
    // A namespace-scoped variable reports its fully-qualified name (e.g.
    // "A::B::j") from GetName(); compare the unqualified spelling.
    if (!var || (var->GetName() != name && var->GetUnqualifiedName() != name))
      continue;

    // An unqualified global lookup must not let a namespace-scoped `NN::a`
    // shadow `::a`, but FindGlobalVariables doesn't filter by scope.
    if (!scope.IsValid()) {
      // A static class member like `A::a` reports a global decl context but
      // isn't reachable as `a` or `::a`.
      if (var->IsStaticMember())
        continue;
      CompilerDeclContext var_ctx = var->GetDeclContext();
      if (var_ctx.IsValid()) {
        bool global_reachable = true;
        for (const clike::DeclarationContext *ctx =
                 TypeSystemClike::GetDeclarationContext(
                     var_ctx.GetOpaqueDeclContext());
             ctx; ctx = ctx->GetParent()) {
          const auto *ns = llvm::dyn_cast<clike::Namespace>(ctx);
          if (!ns || (!ns->IsInline() && !ns->IsAnonymous())) {
            global_reachable = false;
            break;
          }
        }
        if (!global_reachable)
          continue;
      }
    }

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
    const clang::DeclContext *dc, ConstString name, lldb::ModuleSP module,
    const CompilerDeclContext &scope,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Search for a type with this (unqualified) name. The legacy
  // ClangExpressionDeclMap gets type lookups from ClangASTSource; the
  // TypeSystemClike path has no such helper, so do it here. A namespace-scoped
  // lookup restricts the query to the namespace (in one module).
  TypeResults results;
  if (scope.IsValid() && module) {
    TypeQuery query(scope, name, TypeQueryOptions::e_find_one);
    module->FindTypes(query, results);
  } else {
    TypeQuery query(name.GetStringRef(), TypeQueryOptions::e_exact_match |
                                             TypeQueryOptions::e_find_one);
    target->GetImages().FindTypes(nullptr, query, results);
  }
  lldb::TypeSP type_sp = results.GetFirstType();
  if (!type_sp) {
    // No debug info defines this name (e.g. an ObjC class built with -g0), so
    // ask the ObjC runtime. Its first class lookup is a nested expression
    // evaluation that corrupted parser state (TestNamespaceLookup), so only try
    // it in ObjC mode or when an `OBJC_CLASS_$_` symbol exists.
    bool objc_mode = m_ast_context && m_ast_context->getLangOpts().ObjC;
    bool try_runtime = false;
    if (!scope.IsValid()) {
      if (objc_mode) {
        try_runtime = true;
      } else {
        ConstString class_symbol(("OBJC_CLASS_$_" + name.GetStringRef()).str());
        SymbolContextList sc_list;
        target->GetImages().FindSymbolsWithNameAndType(
            class_symbol, lldb::eSymbolTypeObjCClass, sc_list);
        try_runtime = !sc_list.IsEmpty();
      }
    }
    if (try_runtime) {
      if (lldb::ProcessSP process_sp = target->GetProcessSP()) {
        if (ObjCLanguageRuntime *runtime =
                ObjCLanguageRuntime::Get(*process_sp)) {
          if (TypeSystemClike *scratch = GetScratchClike(target)) {
            CompilerType runtime_ct = scratch->CreateRuntimeObjCInterface(
                name, *process_sp, *runtime);
            if (runtime_ct) {
              clang::QualType qt = GetGenerator().Generate(runtime_ct);
              if (!qt.isNull()) {
                if (const auto *obj_type = qt->getAs<clang::ObjCObjectType>()) {
                  if (clang::ObjCInterfaceDecl *iface_decl =
                          obj_type->getInterface()) {
                    GetGenerator().CompleteObjCInterface(iface_decl);
                    decls.push_back(iface_decl);
                    return true;
                  }
                }
              }
            }
          }
        }
      }
    }
    return false;
  }
  // Skip types from JIT'd expression modules. These are LLDB-internal (e.g. the
  // ObjC runtime's `struct ClassInfo`) and would cause spurious redefinition
  // errors.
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

  // Return a typedef's own TypedefDecl. getAsTagDecl() would see through it,
  // and returning the tag under the alias name trips a name-mismatch assertion.
  if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
    decls.push_back(tdt->getDecl());
    return true;
  }
  if (clang::TagDecl *tag = qt->getAsTagDecl()) {
    // Likewise, a template-id type like `S<float>` generates a decl named `S`,
    // which can't be returned for the lookup of `S<float>`.
    if (tag->getIdentifier() && tag->getName() != name.GetStringRef())
      return false;
    // Make sure the members/enumerators are available (e.g. for sizeof or
    // offsetof, which need a complete type).
    if (auto *record = llvm::dyn_cast<clang::RecordDecl>(tag))
      GetGenerator().CompleteRecord(record);
    decls.push_back(tag);
    return true;
  }
  // An Objective-C class (`@interface Foo`) is an ObjCObjectType, not a
  // TagType. Surface its ObjCInterfaceDecl so a bare `Foo` names the class --
  // needed for a class message send (`[Foo sel:...]`) and for casting. Complete
  // it so its methods/ivars are available.
  if (const auto *obj_type = qt->getAs<clang::ObjCObjectType>()) {
    if (clang::ObjCInterfaceDecl *iface_decl = obj_type->getInterface()) {
      GetGenerator().CompleteObjCInterface(iface_decl);
      decls.push_back(iface_decl);
      return true;
    }
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupNamespace(
    const clang::DeclContext *parent_dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target || !m_ast_context)
    return false;

  // Find the namespace `name` in each module, in the global namespace for a
  // top-level lookup or in each entry of the parent's NamespaceMap.
  NamespaceMap map;

  // A global-qualified `::B` must only find a direct child of the global
  // namespace, never a nested `A::B`. Mirrors ClangASTSource::FillNamespaceMap.
  const bool qualified_lookup = IsInQualifiedLookup(parent_dc);

  auto add_from_module = [&](const lldb::ModuleSP &module_sp,
                             const CompilerDeclContext &parent_ctx,
                             bool top_level) {
    if (!module_sp)
      return;
    SymbolFile *sf = module_sp->GetSymbolFile();
    if (!sf)
      return;
    CompilerDeclContext found;
    if (top_level) {
      // Always prefer a root (directly top-level) namespace, so an
      // unqualified `NS2` doesn't spuriously pick up a nested `NS1::NS2` when
      // a root `NS2` also exists (TestNamespace).
      found = sf->FindNamespace(name, CompilerDeclContext(),
                                /*only_root_namespaces=*/true);
      // A global-qualified `::B` stops here: no root namespace named `B`
      // means `::B` doesn't exist, full stop.
      if (!found.IsValid() && !qualified_lookup) {
        // Otherwise accept the first namespace with this name anywhere, as LLDB
        // always has (e.g. `B::other_var` resolving to `A::B`).
        found = sf->FindNamespace(name, CompilerDeclContext());
      }
    } else {
      found = sf->FindNamespace(name, parent_ctx);
    }
    // Only namespaces owned by a TypeSystemClike participate in this path.
    if (found.IsValid() &&
        llvm::isa_and_nonnull<TypeSystemClike>(found.GetTypeSystem()))
      map.emplace_back(module_sp, found);
  };

  const NamespaceMap *parent_map = nullptr;
  const auto *parent_nsd = llvm::dyn_cast<clang::NamespaceDecl>(parent_dc);
  if (parent_nsd) {
    auto it = m_namespace_maps.find(parent_nsd);
    if (it == m_namespace_maps.end())
      return false;
    parent_map = &it->second;
  }

  if (parent_map) {
    // Nested: look for `name` in each module's copy of the parent namespace.
    for (const auto &entry : *parent_map)
      add_from_module(entry.first, entry.second, /*top_level=*/false);
  } else {
    // Top level (parent is the global namespace): search every module.
    for (const lldb::ModuleSP &module_sp : target->GetImages().Modules())
      add_from_module(module_sp, CompilerDeclContext(), /*top_level=*/true);
  }

  if (map.empty())
    return false;

  return MaterializeNamespaceMap(name, std::move(map), decls);
}

bool ClikeExpressionDeclMap::MaterializeNamespaceMap(
    ConstString name, NamespaceMap map,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (map.empty() || !m_ast_context)
    return false;

  // The representative cpp namespace (first module's decl context) this clang
  // NamespaceDecl stands for. Used both to reuse a decl the generator already
  // made and to register the mapping for future type generation.
  const auto *clike_ns = llvm::cast_or_null<clike::Namespace>(
      TypeSystemClike::GetDeclarationContext(
          map.front().second.GetOpaqueDeclContext()));

  // Reuse the generator's NamespaceDecl if it has one. A second decl would form
  // a redeclaration chain whose primary context lacks external visible storage,
  // so lookups (e.g. `A::operator<`) wouldn't reach us.
  clang::ASTContext &ast = *m_ast_context;
  if (clang::NamespaceDecl *nsd =
          GetGenerator().GetRegisteredNamespace(clike_ns)) {
    clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
    m_namespace_maps.try_emplace(nsd, std::move(map));
    decls.push_back(nsd);
    return true;
  }

  // Register the decl before adding it to its parent, which triggers a
  // reentrant lookup. Use its actual parent rather than `parent_dc`: an
  // unqualified `B` can resolve to `A::B`, which must not become reachable as
  // `::B`.
  clang::DeclContext *real_parent =
      GetGenerator().GetDeclContextForNamespace(clike_ns->GetParent());

  // Reuse a namespace an imported C++ module created (e.g. `std`), see
  // CppModuleHandler.
  if (clang::NamespaceDecl *existing = CppModuleHandler::FindImportedNamespace(
          real_parent, name.GetStringRef())) {
    clang::Decl::castToDeclContext(existing)->setHasExternalVisibleStorage(
        true);
    GetGenerator().RegisterNamespace(clike_ns, existing);
    m_namespace_maps.try_emplace(existing, std::move(map));
    decls.push_back(existing);
    return true;
  }

  auto *nsd = clang::NamespaceDecl::Create(
      ast, real_parent, /*Inline=*/false, clang::SourceLocation(),
      clang::SourceLocation(), &ast.Idents.get(name.GetStringRef()),
      /*PrevDecl=*/nullptr,
      /*Nested=*/false);
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  GetGenerator().RegisterNamespace(clike_ns, nsd);
  m_namespace_maps.insert({nsd, std::move(map)});
  real_parent->addDecl(nsd);

  decls.push_back(nsd);
  return true;
}

bool ClikeExpressionDeclMap::EnsureGeneratorNamespaceMap(
    const clang::NamespaceDecl *nsd) {
  if (m_namespace_maps.count(nsd))
    return true;

  // Only a namespace decl the generator materialized itself (while placing a
  // namespace-scoped type) can be recovered this way; a decl the identifier
  // path created is already registered.
  const clike::Namespace *clike_ns = GetGenerator().GetNamespaceForDecl(nsd);
  if (!clike_ns)
    return false;

  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Resolve, per module, the CompilerDeclContext whose cpp namespace is exactly
  // `clike_ns`. FindNamespace matches by name within a parent scope, so walk
  // the parent chain (outermost-first) to build that scope, and confirm
  // identity by comparing the opaque cpp namespace pointer.
  std::function<CompilerDeclContext(SymbolFile *, const clike::Namespace *)>
      resolve = [&](SymbolFile *sf,
                    const clike::Namespace *ns) -> CompilerDeclContext {
    if (!ns)
      return CompilerDeclContext();
    CompilerDeclContext parent = resolve(sf, ns->GetParent());
    // A parent that exists but couldn't be resolved means this chain isn't in
    // this module.
    if (ns->GetParent() && !parent.IsValid())
      return CompilerDeclContext();
    ConstString name(ns->GetName().GetName());
    CompilerDeclContext found = sf->FindNamespace(name, parent);
    if (found.IsValid() &&
        llvm::isa_and_nonnull<TypeSystemClike>(found.GetTypeSystem()) &&
        TypeSystemClike::GetDeclarationContext(found.GetOpaqueDeclContext()) ==
            ns)
      return found;
    return CompilerDeclContext();
  };

  NamespaceMap map;
  for (const lldb::ModuleSP &module_sp : target->GetImages().Modules()) {
    if (!module_sp)
      continue;
    SymbolFile *sf = module_sp->GetSymbolFile();
    if (!sf)
      continue;
    CompilerDeclContext found = resolve(sf, clike_ns);
    if (found.IsValid())
      map.emplace_back(module_sp, found);
  }

  if (map.empty())
    return false;

  m_namespace_maps.insert({nsd, std::move(map)});
  return true;
}

bool ClikeExpressionDeclMap::LookupInNamespace(
    const clang::NamespaceDecl *nsd, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  auto it = m_namespace_maps.find(nsd);
  if (it == m_namespace_maps.end())
    return false;
  const NamespaceMap &map = it->second;
  auto *dc = const_cast<clang::NamespaceDecl *>(nsd);

  // A name inside a namespace can be a nested namespace, a type, a variable or
  // a function. Try a nested namespace first (so a qualified `A::B::x` keeps
  // descending), then the value/type entities. Fan the search out over every
  // module that has this namespace.
  if (LookupNamespace(dc, name, decls))
    return true;

  bool added = false;
  for (const auto &entry : map) {
    const lldb::ModuleSP &module_sp = entry.first;
    const CompilerDeclContext &scope = entry.second;
    // Prefer a variable, then a function, then a type (matching the TU-scope
    // ordering), but collect across modules.
    if (LookupGlobalVariable(dc, name, module_sp, scope, decls)) {
      added = true;
      break;
    }
    if (LookupFunctions(dc, name, module_sp, scope, decls))
      added = true;
    if (!added && LookupType(dc, name, module_sp, scope, decls)) {
      added = true;
      break;
    }
  }

  // TypeSystemClang merges same-named namespaces, so `B::func()` can find
  // `A::B::func` even if the resolved `B` has no `func`. Emulate that on a
  // miss.
  if (!added)
    added = LookupFunctions(dc, name, /*module=*/nullptr, CompilerDeclContext(),
                            decls, /*shared_seen=*/nullptr,
                            /*require_ns_name=*/nsd->getName());
  return added;
}

bool ClikeExpressionDeclMap::LookupInFrameNamespaces(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  StackFrame *frame = m_exe_ctx.GetFramePtr();
  if (!frame)
    return false;

  SymbolContext sc = frame->GetSymbolContext(lldb::eSymbolContextFunction |
                                             lldb::eSymbolContextBlock);
  Block *function_block = sc.GetFunctionBlock();
  if (!function_block || !sc.module_sp)
    return false;
  lldb::ModuleSP module = sc.module_sp;

  // The frame's TypeSystemClike (owns the namespaces of the module the frame is
  // in). Used both to resolve the frame's own namespace scope and its active
  // using-directives.
  auto ts_or_err =
      module->GetTypeSystemForLanguage(lldb::eLanguageTypeC_plus_plus);
  if (!ts_or_err) {
    llvm::consumeError(ts_or_err.takeError());
    return false;
  }
  auto *ts = llvm::dyn_cast_or_null<TypeSystemClike>(ts_or_err->get());
  if (!ts)
    return false;

  // A `using` declaration in scope at the PC takes precedence over
  // using-directives.
  Block *pc_block = sc.block ? sc.block : function_block;
  for (const auto &decl : ts->GetUsingDeclarations(*pc_block)) {
    if (decl.first != name || !decl.second.IsValid())
      continue;
    if (LookupGlobalVariable(dc, name, module, decl.second, decls))
      return true;
    if (LookupFunctions(dc, name, module, decl.second, decls))
      return true;
    if (LookupType(dc, name, module, decl.second, decls))
      return true;
  }

  // Then honor the `using namespace` directives lexically in scope at the
  // current PC: a `using namespace ns2;` makes an unqualified `value` resolve
  // to `ns2::value`. Search the innermost block containing the PC (falling back
  // to the function block).
  for (const CompilerDeclContext &used :
       ts->GetUsingDirectiveNamespaces(*pc_block)) {
    if (!used.IsValid())
      continue;
    if (LookupGlobalVariable(dc, name, module, used, decls))
      return true;
    if (LookupFunctions(dc, name, module, used, decls))
      return true;
    if (LookupType(dc, name, module, used, decls))
      return true;
  }

  // Then honor the frame's enclosing namespace scope: walk the namespaces the
  // frame function is declared in, innermost-first, doing a scoped lookup in
  // each. Members of the frame's own namespace shadow those of its parents.
  CompilerDeclContext frame_ctx = function_block->GetDeclContext();
  if (!frame_ctx ||
      !llvm::isa_and_nonnull<TypeSystemClike>(frame_ctx.GetTypeSystem()))
    return false;
  // Collect functions from every enclosing scope, deviating from C++ name
  // hiding and deduping only identical signatures. Variables and types are
  // hidden by the innermost declaration.
  llvm::StringSet<> fn_seen;
  bool found_function = false;
  for (const clike::Namespace *ns = GetFunctionNamespace(frame_ctx); ns;
       ns = ns->GetParent()) {
    CompilerDeclContext scope = ts->GetCompilerDeclContext(ns);
    if (!found_function && LookupGlobalVariable(dc, name, module, scope, decls))
      return true;
    if (LookupFunctions(dc, name, module, scope, decls, &fn_seen))
      found_function = true;
    if (!found_function && LookupType(dc, name, module, scope, decls))
      return true;
  }
  return found_function;
}

bool ClikeExpressionDeclMap::LookupInFrameClass(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  StackFrame *frame = m_exe_ctx.GetFramePtr();
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!frame || !target)
    return false;

  SymbolContext sc = frame->GetSymbolContext(lldb::eSymbolContextFunction |
                                             lldb::eSymbolContextBlock);
  Block *function_block = sc.GetFunctionBlock();
  if (!function_block || !sc.module_sp)
    return false;

  auto ts_or_err =
      sc.module_sp->GetTypeSystemForLanguage(lldb::eLanguageTypeC_plus_plus);
  if (!ts_or_err) {
    llvm::consumeError(ts_or_err.takeError());
    return false;
  }
  auto *ts = llvm::dyn_cast_or_null<TypeSystemClike>(ts_or_err->get());
  if (!ts)
    return false;

  // The class the frame function is a member of (if any). Derived from the
  // function itself, so this also covers static member functions (no `this`).
  CompilerType class_type = ts->GetOwningClassForFunction(*function_block);
  if (!class_type)
    return false;

  // A static data member of `Class` is emitted as a global whose qualified name
  // is `Class::member` (e.g. `A<int>::s_a`). Build that spelling to match it.
  std::string class_name = class_type.GetTypeName();
  if (class_name.empty())
    return false;
  std::string qualified = class_name;
  qualified += "::";
  qualified += name.GetStringRef();
  ConstString qualified_name(qualified);

  VariableList vars;
  target->GetImages().FindGlobalVariables(name, -1, vars);
  for (size_t i = 0, e = vars.GetSize(); i != e; ++i) {
    VariableSP var = vars.GetVariableAtIndex(i);
    // Only a static data member of exactly this class (matched by its
    // fully-qualified name) resolves for an unqualified reference here.
    if (!var || !var->IsStaticMember() || var->GetName() != qualified_name)
      continue;
    if (var->GetUnqualifiedName() != name)
      continue;

    Type *var_type = var->GetType();
    if (!var_type)
      continue;
    CompilerType var_clike_type = var_type->GetFullCompilerType();
    if (!var_clike_type || !var_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    clang::QualType qt = GetGenerator().Generate(var_clike_type);
    if (qt.isNull()) {
      LLDB_LOG(
          log,
          "ClikeEDM: couldn't generate a parser type for static member {0}",
          qualified_name);
      continue;
    }

    // Represented by a reference to its storage (unless already a reference),
    // like the global-variable path, so the materializer binds it to the
    // member's load address.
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
  entity->SetName(name.GetString());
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
                                                   std::string name,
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
                                              std::string &name,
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
  name = member_sp->GetName().str();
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
  // Without a symbol table entry (e.g. stripped binary with a dSYM), ask the
  // ObjC runtime, which can resolve ivar offset symbols from class metadata.
  // Mirrors ClangExpressionDeclMap::GetSymbolAddress.
  if (lldb::ProcessSP process_sp = m_exe_ctx.GetProcessSP()) {
    if (ObjCLanguageRuntime *runtime = ObjCLanguageRuntime::Get(*process_sp)) {
      lldb::addr_t runtime_addr = runtime->LookupRuntimeSymbol(name);
      if (runtime_addr != LLDB_INVALID_ADDRESS)
        return runtime_addr;
    }
  }
  return LLDB_INVALID_ADDRESS;
}
