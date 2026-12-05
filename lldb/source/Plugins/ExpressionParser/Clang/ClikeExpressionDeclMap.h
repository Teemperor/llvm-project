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
#include "lldb/Target/ExecutionContext.h"
#include "lldb/lldb-public.h"

#include "llvm/ADT/SmallVector.h"

#include <memory>
#include <optional>

namespace clang {
class ASTContext;
class DeclContext;
class DeclarationName;
class FunctionDecl;
class NamedDecl;
class RecordDecl;
class TagDecl;
} // namespace clang

namespace lldb_private {

class PersistentExpressionState;

/// Resolves external entities for a Clang-parsed expression out of the
/// module-level TypeSystemClike (which has no Clang AST), and lays out the
/// materialization struct / reports results.
///
/// This is the TypeSystemClike counterpart of ClangExpressionDeclMap. It does
/// not inherit from it and never references TypeSystemClang: it acts as a
/// clang::ExternalASTSource (through a proxy), synthesizes the Clang types the
/// parser needs via ClangASTGenerator (writing into the parser's raw
/// clang::ASTContext), and maps the expression's result type back onto a
/// TypeSystemClike type stored in the scratch TypeSystemClike.
class ClikeExpressionDeclMap : public ExpressionDeclMap {
public:
  ClikeExpressionDeclMap(
      bool keep_result_in_memory,
      Materializer::PersistentVariableDelegate *result_delegate,
      const lldb::TargetSP &target);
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
  bool LayoutRecordType(
      const clang::RecordDecl *record, uint64_t &size, uint64_t &alignment,
      llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &base_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &vbase_offsets);
  void StartTranslationUnit();

private:
  ClangASTGenerator &GetGenerator();
  uint64_t GetParserID() const { return (uint64_t)this; }

  /// FindExternalVisibleDecls for the identifier \p sname in the translation
  /// unit \p dc.
  bool FindVisibleDeclsInTranslationUnit(
      const clang::DeclContext *dc, llvm::StringRef sname,
      llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a local variable by name in the current frame and create a
  /// reference-typed VarDecl for it in \p dc.
  bool LookupLocalVariable(const clang::DeclContext *dc, ConstString name,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Resolve free functions named \p name and generate FunctionDecls (with asm
  /// labels) for them so an expression can call them. Generated decls are
  /// placed in \p dc.
  bool LookupFunctions(const clang::DeclContext *dc, ConstString name,
                       llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Fallback for a call to a code symbol with no debug info (e.g. a libc
  /// function like `strlen`): find a code/resolver symbol named \p name and
  /// synthesize a generic variadic `__unknown_anytype ()` FunctionDecl bound to
  /// the symbol's load address (materialized via Materializer::AddSymbol). The
  /// expression must cast the call to a concrete type. Only used at
  /// translation-unit scope after every debug-info candidate (function,
  /// variable, type, namespace) failed, so a debug-info entity is never
  /// shadowed by a bare symbol.
  bool LookupSymbolFunction(const clang::DeclContext *dc, ConstString name,
                            llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Find the preferred callable code/resolver symbol named \p name in the
  /// target (an external symbol wins over a file-local one; a re-exported
  /// symbol is resolved to its target). Returns null when no callable symbol
  /// exists. Shared by LookupSymbolFunction and the module-vendor function
  /// path, both of which need the symbol's load address to lower a call.
  const Symbol *FindCallableSymbol(ConstString name);

  /// Bind a generated FunctionDecl to a target symbol so the materializer
  /// resolves the callee to the symbol's load address (used when the decl
  /// carries no FunctionCallLabel asm label of its own).
  void BindFunctionDeclToSymbol(clang::FunctionDecl *fd, const Symbol *symbol);

  /// Look up a data symbol named \p name that has no debug info (e.g. a global
  /// variable in a stripped/hidden translation unit) and create a VarDecl of
  /// type `void *&` bound to the symbol's load address (materialized via
  /// Materializer::AddSymbol). Only used at translation-unit scope after every
  /// debug-info candidate (variable, function, type, namespace) failed, so a
  /// debug-info entity is never shadowed by a bare symbol. Mirrors the legacy
  /// ClangExpressionDeclMap::AddOneGenericVariable path. Any ambiguity/error
  /// from choosing among conflicting symbols is reported as a parser
  /// diagnostic.
  bool LookupGlobalDataSymbol(const clang::DeclContext *dc, ConstString name,
                              llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a global (or file-static) variable named \p name and create a
  /// VarDecl referencing its storage, mirroring LookupLocalVariable.
  bool LookupGlobalVariable(const clang::DeclContext *dc, ConstString name,
                            llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a type named \p name and generate a decl for it so the expression
  /// can name it (e.g. in a cast, \c sizeof, or \c offsetof).
  bool LookupType(const clang::DeclContext *dc, ConstString name,
                  llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a persistent expression variable (e.g. a prior result \c $0 or a
  /// user variable \c $foo) and create a reference-typed VarDecl for it.
  bool
  LookupPersistentVariable(const clang::DeclContext *dc, ConstString name,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Look up a persistent TYPE (e.g. \c struct $foo declared by an earlier
  /// `expression struct $foo {...};`, or a persistent typedef \c $bar from
  /// `expression typedef int $bar`) and generate a fresh decl for it in the
  /// current expression's ASTContext so it can be named again (e.g. `struct
  /// $foo $my_foo;` or `$bar i;`). Mirrors LookupType's "generate, then
  /// surface the TypedefDecl vs the TagDecl, and complete a record" dance.
  ///
  /// Also used for an ordinary (non-`$`-prefixed) class/struct/union/enum/
  /// typedef declared by an earlier *top-level* expression (`expr
  /// --top-level -- struct Foo {...};`): ClangUserExpressionHelper::
  /// CommitPersistentDecls persists every top-level TypeDecl regardless of
  /// name (only a function/variable top-level decl is excluded -- its body
  /// would need to be re-emitted into a new expression's IR every time it's
  /// referenced, which this path does not do). A plain (non-top-level)
  /// `expr struct Foo {...};` is unaffected: MaybeRecordPersistentType still
  /// only records a `$`-prefixed TypeDecl declared inside the `$__lldb_expr`
  /// body, matching TypeSystemClang. The caller (FindExternalVisibleDecls'
  /// free-name branch) only tries this after every debug-info candidate
  /// misses, so a persistent type never shadows a same-named real type/
  /// global.
  bool LookupPersistentType(const clang::DeclContext *dc, ConstString name,
                            llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Fallback for a `$`-prefixed name that isn't a known persistent variable:
  /// treat it as a register name (e.g. `$arg1`, `$pc`, `$sp`) and, if the
  /// current execution context's RegisterContext knows it, create a VarDecl
  /// of a builtin type matching the register's encoding/size, bound to the
  /// register's value so the materializer can read it. Mirrors
  /// ClangExpressionDeclMap::AddOneRegister.
  bool LookupRegister(const clang::DeclContext *dc, ConstString name,
                      llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  /// Create the synthetic `$__lldb_local_vars` namespace.
  clang::NamedDecl *
  CreateLocalVarsNamespace(const clang::DeclContext *dc,
                           llvm::SmallVectorImpl<clang::NamedDecl *> &decls);

  const lldb::TargetSP m_target;
  Materializer::PersistentVariableDelegate *m_result_delegate;
  bool m_keep_result_in_memory;

  clang::ASTContext *m_ast_context = nullptr;
  std::optional<ClangASTGenerator> m_generator;

  /// Whether a free function/variable/type/namespace lookup at TU scope is
  /// serviced at all (see the `!m_lookups_enabled` check in
  /// FindExternalVisibleDecls). On by default: an ordinary `expr ...`/`frame
  /// variable` needs every name resolved from the moment parsing starts (it
  /// has no equivalent of the "wait for a $-marker" moment the legacy
  /// ClangASTSource gate relies on -- see the comment at that check for why
  /// the gate exists at all). ClangUtilityFunctionHelper::ResetDeclMap turns
  /// this off for its self-contained utility-function decl maps, the one
  /// case that actually needs the gate.
  bool m_lookups_enabled = true;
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
