//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLIKEEXPRESSIONDECLMAP_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLIKEEXPRESSIONDECLMAP_H

#include "ClangASTGenerator.h"
#include "ClangExpressionVariable.h"
#include "ExpressionDeclMap.h"

#include "lldb/Core/Value.h"
#include "lldb/Expression/Materializer.h"
#include "lldb/Symbol/CompilerDeclContext.h"
#include "lldb/Target/ExecutionContext.h"
#include "lldb/lldb-public.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSet.h"

#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace clang {
class ASTContext;
class DeclContext;
class DeclarationName;
class FunctionDecl;
class NamedDecl;
class NamespaceDecl;
class ObjCInterfaceDecl;
class RecordDecl;
class TagDecl;
} // namespace clang

namespace lldb_private {

class PersistentExpressionState;

/// The TypeSystemClike counterpart of ClangExpressionDeclMap. Acts as the
/// parser's clang::ExternalASTSource, generates the Clang decls it needs from
/// TypeSystemClike types via ClangASTGenerator, and maps the result type back
/// into the scratch TypeSystemClike. Never uses TypeSystemClang.
class ClikeExpressionDeclMap : public ExpressionDeclMap {
public:
  ClikeExpressionDeclMap(
      bool keep_result_in_memory,
      Materializer::PersistentVariableDelegate *result_delegate,
      const lldb::TargetSP &target, ValueObject *ctx_obj,
      bool ignore_context_qualifiers);
  ~ClikeExpressionDeclMap() override;

  // ExpressionDeclMap
  bool WillParse(ExecutionContext &exe_ctx,
                 Materializer *materializer) override;
  void DidParse() override;
  void InstallCodeGenerator(clang::ASTConsumer *code_gen) override;
  void InstallDiagnosticManager(DiagnosticManager &diag_manager) override;
  void SetLookupsEnabled(bool enabled) override { m_lookups_enabled = enabled; }
  llvm::IntrusiveRefCntPtr<clang::ExternalASTSource> CreateProxy() override;
  CompilerType WrapType(clang::QualType qt) override;
  bool AddPersistentVariable(const clang::NamedDecl *decl, ConstString name,
                             TypeFromParser type, bool is_result,
                             bool is_lvalue) override;
  bool AddValueToStruct(const clang::NamedDecl *decl, ConstString name,
                        llvm::Value *value, size_t size,
                        lldb::offset_t alignment) override;
  bool DoStructLayout() override;
  bool GetStructInfo(uint32_t &num_elements, size_t &size,
                     lldb::offset_t &alignment) override;
  bool GetStructElement(const clang::NamedDecl *&decl, llvm::Value *&value,
                        lldb::offset_t &offset, ConstString &name,
                        uint32_t index) override;
  lldb::addr_t GetSymbolAddress(ConstString name,
                                lldb::SymbolType symbol_type) override;
  bool IsClikeDeclMap() const override { return true; }

  /// Give the map the parser's clang::ASTContext (called from
  /// ClangExpressionParser::ParseInternal).
  void InstallASTContext(clang::ASTContext &ast);

  // Called by the ExternalASTSource proxy (see CreateProxy).
  bool
  FindExternalVisibleDecls(const clang::DeclContext *dc,
                           clang::DeclarationName name,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);
  /// True while ClangASTGenerator is synthesizing decls. The proxy uses this to
  /// avoid caching a negative lookup result that was only skipped because we
  /// were mid-generation (see FindExternalVisibleDecls), which would otherwise
  /// hide a function that is genuinely referenced later.
  bool IsGeneratingDecls() const {
    return m_generator && m_generator->IsGenerating();
  }
  void CompleteType(clang::TagDecl *tag_decl);
  void CompleteType(clang::ObjCInterfaceDecl *iface_decl);
  bool LayoutRecordType(
      const clang::RecordDecl *record, uint64_t &size, uint64_t &alignment,
      llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &base_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &vbase_offsets);
  void StartTranslationUnit();

  /// Called by Sema when it starts a qualified name lookup into \p dc.
  void StartedQualifiedLookup(const clang::DeclContext *dc) {
    m_qualified_lookup_contexts.push_back(dc);
  }

  /// Called by Sema when it finishes a qualified name lookup into \p dc.
  void FinishedQualifiedLookup(const clang::DeclContext *dc) {
    assert(!m_qualified_lookup_contexts.empty() &&
           m_qualified_lookup_contexts.back() == dc &&
           "Unbalanced qualified lookup notifications");
    m_qualified_lookup_contexts.pop_back();
  }

  /// Returns true if Sema is currently performing a qualified name lookup
  /// into \p dc.
  bool IsInQualifiedLookup(const clang::DeclContext *dc) const {
    return llvm::is_contained(m_qualified_lookup_contexts, dc);
  }

private:
  /// The DeclContexts Sema is currently performing a qualified lookup into
  /// (see StartedQualifiedLookup).
  llvm::SmallVector<const clang::DeclContext *, 2> m_qualified_lookup_contexts;

  ClangASTGenerator &GetGenerator();
  uint64_t GetParserID() const { return reinterpret_cast<uintptr_t>(this); }

  /// FindExternalVisibleDecls for the identifier \p sname in the namespace
  /// \p nsd.
  bool
  FindVisibleDeclsInNamespace(const clang::NamespaceDecl *nsd,
                              llvm::StringRef sname,
                              llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// FindExternalVisibleDecls for \p name (spelled \p sname) in the record
  /// \p rd.
  bool
  FindVisibleDeclsInRecord(const clang::RecordDecl *rd,
                           clang::DeclarationName name, llvm::StringRef sname,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// FindExternalVisibleDecls for \p name (spelled \p sname) in the
  /// translation unit \p dc.
  bool FindVisibleDeclsInTranslationUnit(
      const clang::DeclContext *dc, clang::DeclarationName name,
      llvm::StringRef sname, llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a local variable by name in the current frame and create a
  /// reference-typed VarDecl for it in \p dc.
  bool LookupLocalVariable(const clang::DeclContext *dc, ConstString name,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Create the synthetic `$__lldb_local_vars` namespace.
  clang::NamedDecl *
  CreateLocalVarsNamespace(const clang::DeclContext *dc,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Provide `$__lldb_class` (the type of the enclosing method's object) so an
  /// expression evaluated in a member function can use `this` and reach members
  /// unqualified. Mirrors ClangExpressionDeclMap::LookUpLldbClass' `this`-based
  /// path.
  void LookUpLldbClass(clang::DeclarationName name,
                       llvm::SmallVectorImpl<clang::NamedDecl *> &decls);
  CompilerType GetLldbClassType();

  /// Provide `$__lldb_objc_class`, the enclosing ObjC method's class: the
  /// pointee of `self` for an instance method, or the class named in the
  /// `+[Class sel]` function name for a class method. Mirrors
  /// ClangExpressionDeclMap::LookUpLldbObjCClass.
  void LookUpLldbObjCClass(clang::DeclarationName name,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Resolve free overloaded operators for the operator name \p name. If
  /// \p scope_ns is set the lookup is qualified (`A::operator<`) and only
  /// operators in that namespace are found and placed there.
  bool LookupOperatorFunctions(const clang::DeclContext *dc,
                               clang::DeclarationName name,
                               llvm::SmallVectorImpl<clang::NamedDecl *> &decls,
                               const clang::NamespaceDecl *scope_ns = nullptr);

  /// The NamespaceDecl for the namespace of operator \p function, so ADL finds
  /// it for `a < b`. Null for a global operator.
  clang::DeclContext *GetOperatorDeclContext(Function *function);

  /// Generate FunctionDecls in \p dc for free functions named \p name, in
  /// \p scope if valid, otherwise target-wide. \p shared_seen dedups by
  /// signature across calls. A non-empty \p require_ns_name matches any
  /// enclosing namespace with that basename, like TypeSystemClang's lumping.
  bool LookupFunctions(const clang::DeclContext *dc, ConstString name,
                       lldb::ModuleSP module, const CompilerDeclContext &scope,
                       llvm::SmallVectorImpl<clang::NamedDecl *> &decls,
                       llvm::StringSet<> *shared_seen = nullptr,
                       llvm::StringRef require_ns_name = {});

  /// Fallback for a code symbol without debug info (e.g. `strlen`): create a
  /// variadic `__unknown_anytype` FunctionDecl bound to the symbol's address.
  /// Only used at TU scope after all debug-info candidates failed.
  bool LookupSymbolFunction(const clang::DeclContext *dc, ConstString name,
                            llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Find the preferred callable code/resolver symbol named \p name (external
  /// before file-local, re-exports resolved). Returns null if there is none.
  const Symbol *FindCallableSymbol(ConstString name);

  /// Bind a generated FunctionDecl to a target symbol so the materializer
  /// resolves the callee to the symbol's load address (used when the decl
  /// carries no FunctionCallLabel asm label of its own).
  void BindFunctionDeclToSymbol(clang::FunctionDecl *fd, const Symbol *symbol);

  /// Generate a FunctionDecl for a function only declared in an imported Clang
  /// module (e.g. `getpid` after `@import Darwin`) with its real signature,
  /// bound to the callable symbol. Only used if a module was already imported
  /// this session.
  bool LookupModuleFunctions(const clang::DeclContext *dc, ConstString name,
                             llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Fallback for a data symbol without debug info: create a `void *&` VarDecl
  /// bound to the symbol's address. Only used at TU scope after all debug-info
  /// candidates failed. Mirrors ClangExpressionDeclMap::AddOneGenericVariable.
  bool LookupGlobalDataSymbol(const clang::DeclContext *dc, ConstString name,
                              llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a global (or file-static) variable named \p name and create a
  /// VarDecl referencing its storage, mirroring LookupLocalVariable. When
  /// \p scope is a valid namespace the search is restricted to it (in
  /// \p module); otherwise the whole target is searched.
  bool LookupGlobalVariable(const clang::DeclContext *dc, ConstString name,
                            lldb::ModuleSP module,
                            const CompilerDeclContext &scope,
                            llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a type named \p name and generate a decl for it so the expression
  /// can name it (e.g. in a cast, \c sizeof, or \c offsetof). When \p scope is
  /// a valid namespace the search is restricted to it (in \p module);
  /// otherwise the whole target is searched.
  bool LookupType(const clang::DeclContext *dc, ConstString name,
                  lldb::ModuleSP module, const CompilerDeclContext &scope,
                  llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// A C++ namespace named \p name can live in several modules; this is the
  /// per-module (module, namespace decl context) list the legacy path calls a
  /// "namespace map".
  using NamespaceMap =
      std::vector<std::pair<lldb::ModuleSP, CompilerDeclContext>>;

  /// If \p name is a C++ namespace visible in \p parent_dc, create a
  /// NamespaceDecl for it there with external visible storage, cache its
  /// NamespaceMap, and push it into \p decls.
  bool LookupNamespace(const clang::DeclContext *parent_dc, ConstString name,
                       llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Create or reuse the NamespaceDecl for \p map under its actual parent
  /// namespace (not necessarily where the lookup started), give it external
  /// visible storage, cache \p map and push the decl into \p decls.
  bool
  MaterializeNamespaceMap(ConstString name, NamespaceMap map,
                          llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Resolve a name looked up inside a namespace decl \p nsd we created: fan
  /// the lookup out over the namespace's NamespaceMap (nested namespaces,
  /// types, variables, functions).
  bool LookupInNamespace(const clang::NamespaceDecl *nsd, ConstString name,
                         llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Add a NamespaceMap for a namespace decl ClangASTGenerator created on its
  /// own so member lookups inside it route back here. Returns false if \p nsd
  /// isn't generator-owned or its namespace isn't found in any module.
  bool EnsureGeneratorNamespaceMap(const clang::NamespaceDecl *nsd);

  /// Search the frame function's enclosing namespaces innermost-first for
  /// \p name, so in `A::B::f` an unqualified `x` finds `A::B::x`, then `A::x`,
  /// before the global search. Decls are created in \p dc (the TU).
  bool
  LookupInFrameNamespaces(const clang::DeclContext *dc, ConstString name,
                          llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// If the frame function is a (possibly static) member function, resolve
  /// \p name to a static data member of its class (e.g. `s_a` to `A::s_a`),
  /// which the global search rejects so it can't shadow `::s_a`. Decls are
  /// created in \p dc (the translation unit).
  bool LookupInFrameClass(const clang::DeclContext *dc, ConstString name,
                          llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a persistent expression variable (e.g. a prior result \c $0 or a
  /// user variable \c $foo) and create a reference-typed VarDecl for it.
  bool
  LookupPersistentVariable(const clang::DeclContext *dc, ConstString name,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a persistent type declared by an earlier expression (e.g.
  /// `struct $foo {...};`) and generate a fresh decl for it in this
  /// expression's ASTContext. Only tried after all debug-info candidates
  /// missed, so it never shadows a real type.
  bool LookupPersistentType(const clang::DeclContext *dc, ConstString name,
                            llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Fallback for a `$`-prefixed name that isn't a persistent variable: if it
  /// names a register (e.g. `$pc`), create a VarDecl of a matching builtin
  /// type bound to it. Mirrors ClangExpressionDeclMap::AddOneRegister.
  bool LookupRegister(const clang::DeclContext *dc, ConstString name,
                      llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  const lldb::TargetSP m_target;
  ValueObject *m_ctx_obj;
  Materializer::PersistentVariableDelegate *m_result_delegate;
  bool m_keep_result_in_memory;
  /// Set for `--c++-ignore-context-qualifiers`: the synthesized `$__lldb_expr`
  /// method drops the enclosing method's cv-qualifiers, matching the
  /// definition emitted by ClangExpressionSourceCode.
  bool m_ignore_context_qualifiers = false;

  clang::ASTContext *m_ast_context = nullptr;
  std::optional<ClangASTGenerator> m_generator;

  /// The NamespaceMap (per-module namespace decl contexts) for each
  /// clang::NamespaceDecl we synthesized, so a member lookup inside it can be
  /// fanned out to the right modules/namespaces. Also serves as the cache that
  /// keeps a namespace decl unique per name/scope.
  llvm::DenseMap<const clang::NamespaceDecl *, NamespaceMap> m_namespace_maps;

  /// FunctionDecls generated this parse, keyed by function user id. A function
  /// can be found by both ordinary lookup and ADL; reusing the decl avoids an
  /// ambiguous overload set of identical declarations.
  llvm::DenseMap<lldb::user_id_t, clang::FunctionDecl *> m_generated_functions;

  /// Whether free names at TU scope are looked up at all. Turned off only by
  /// ClangUtilityFunctionHelper::ResetDeclMap for self-contained utility
  /// functions (see FindExternalVisibleDecls).
  bool m_lookups_enabled = true;
  /// Set while LookupOperatorFunctions is running. Adding a generated operator
  /// decl into its (external-visible) namespace makes clang reconcile that
  /// name, which routes an operator lookup back here; this guard stops that
  /// reentrant lookup from recursively resolving the same operators.
  bool m_resolving_operators = false;
  /// Names whose resolution is in flight, so a reentrant lookup for them is
  /// not serviced twice. Keyed on the identifier only, not (context, name).
  /// Mirrors ClangASTSource::m_active_lookups.
  llvm::DenseSet<const clang::IdentifierInfo *> m_active_lookups;
  ExecutionContext m_exe_ctx;
  Materializer *m_materializer = nullptr;
  clang::ASTConsumer *m_code_gen = nullptr;
  DiagnosticManager *m_diagnostics = nullptr;
  PersistentExpressionState *m_persistent_vars = nullptr;
  lldb::ByteOrder m_byte_order = lldb::eByteOrderInvalid;
  uint32_t m_addr_byte_size = 0;

  /// All entities that were looked up for the parser.
  ExpressionVariableList m_found_entities;
  /// All entities that need to be placed in the materialization struct.
  ExpressionVariableList m_struct_members;

  lldb::offset_t m_struct_alignment = 0;
  size_t m_struct_size = 0;
  bool m_struct_laid_out = false;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLIKEEXPRESSIONDECLMAP_H
