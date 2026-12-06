//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "LookupInternal.h"
#include "Plugins/ExpressionParser/Clang/ClangTypeConverter.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Expression/DiagnosticManager.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/Target.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/DeclarationName.h"
#include "clang/Sema/ExternalSemaSource.h"
#include "llvm/ADT/ScopeExit.h"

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

TypeSystemClike *lldb_private::GetScratchClike(Target *target) {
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
      if (EnsureGeneratorNamespaceMap(nsd))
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
    LookUpLldbObjCClass(decls);
    return !decls.empty();
  }
  if (sname == "$__lldb_local_vars") {
    CreateLocalVarsNamespace(decls);
    return true;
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
    // A bare name at TU scope can refer to a local variable in the current
    // frame even when local variables are not injected as members of the
    // synthetic `$__lldb_local_vars` namespace (i.e. when the
    // `target.experimental.inject-local-vars` setting is off). This mirrors
    // ClangExpressionDeclMap, which always performs a local-variable lookup
    // for unqualified names before falling back to globals. A context-object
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
    // Tried before the symbol fallback so a module function like `getpid` gets
    // its real signature instead of `__unknown_anytype`.
    if (!found)
      found = LookupModuleFunctions(ConstString(sname), decls);
    // Last resort: a code symbol without debug info (e.g. `strlen`). The
    // expression must cast the call to a concrete type.
    if (!found)
      found = LookupSymbolFunction(ConstString(sname), decls);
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
